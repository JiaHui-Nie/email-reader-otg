"""Check actual HTML preview layout and isolation in an installed Chromium browser."""
import argparse
import html
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]


class PreviewHandler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT), **kwargs)

    def do_GET(self):
        path = self.path.split('?', 1)[0]
        if path.startswith('/forbidden/'):
            self.server.forbidden.append(self.path)
            self.send_error(404)
            return
        if path in ('/api/messages', '/test-requests', '/api/folders'):
            if path == '/api/folders':
                data = self.server.folders
            elif path == '/test-requests':
                data = self.server.forbidden
            else:
                data = {'configured': True, 'total': 3, 'max_messages': 20, 'messages': [],
                        'account': 'demo@example.test', 'mailbox': 'INBOX', 'last_success': '2026-12-26 10:00:00'}
            body = json.dumps(data).encode('utf-8')
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path.startswith('/api/i18n/'):
            name = self.path[len('/api/i18n/'):]
            i18n_dir = ROOT / 'web' / 'i18n'
            if name == 'manifest':
                target = i18n_dir / 'manifest.json'
            elif re.fullmatch(r'[A-Za-z0-9_-]+', name):
                try:
                    codes = [entry.get('code') for entry in json.loads((i18n_dir / 'manifest.json').read_text(encoding='utf-8'))]
                except (OSError, ValueError):
                    codes = []
                target = i18n_dir / (name + '.json') if name in codes else None
            else:
                target = None
            if target is None or not target.is_file():
                self.send_error(404)
                return
            body = target.read_bytes()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json; charset=utf-8')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path not in ('/tests/html_preview.html', '/web/index.html'):
            self.send_error(404)
            return
        super().do_GET()

    def log_message(self, *args):
        pass


def find_browser():
    for name in ('chromium', 'chromium-browser', 'google-chrome', 'chrome', 'msedge'):
        executable = shutil.which(name)
        if executable:
            return executable
    for name in ('Google Chrome', 'Chromium', 'Microsoft Edge'):
        candidate = Path('/Applications') / (name + '.app') / 'Contents' / 'MacOS' / name
        if candidate.is_file():
            return str(candidate)
    for directory in (os.environ.get('PROGRAMFILES'), os.environ.get('PROGRAMFILES(X86)'), os.environ.get('LOCALAPPDATA')):
        if not directory:
            continue
        for name in ('Google/Chrome/Application/chrome.exe', 'Microsoft/Edge/Application/msedge.exe'):
            candidate = Path(directory) / name
            if candidate.is_file():
                return str(candidate)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--browser', help='Path to Chromium, Chrome or Edge')
    parser.add_argument('--serve', action='store_true', help='Serve tests for an interactive browser')
    parser.add_argument('--port', type=int, default=0)
    args = parser.parse_args()
    executable = args.browser or find_browser()
    if not args.serve and not executable:
        print('SKIP: install Chromium, Chrome or Edge, or pass --browser')
        return 77
    with ThreadingHTTPServer(('127.0.0.1', args.port), PreviewHandler) as server:
        server.forbidden = []
        # 文件夹测试数据：特殊用途属性、名称回退、多级 "/" 路径与 modified UTF-7 编码名称
        server.folders = {
            'section': 'imap', 'delimiter': '/',
            'folders': [
                {'name': 'INBOX', 'attributes': '(\\hasnochildren)'},
                {'name': 'Sent', 'attributes': '(\\hasnochildren \\sent)'},
                {'name': 'Drafts', 'attributes': '(\\hasnochildren)'},
                {'name': '&XfJSIJZkkK5O9g-', 'attributes': '(\\hasnochildren \\trash)'},
                {'name': 'Spam', 'attributes': '(\\hasnochildren)'},
                {'name': 'Work', 'attributes': '(\\noselect \\haschildren)'},
                {'name': 'Work/Projects', 'attributes': '(\\hasnochildren)'},
                {'name': 'Work/Projects/2026', 'attributes': '(\\hasnochildren)'},
                {'name': 'Work/Projects/&bUuL1Q-', 'attributes': '(\\hasnochildren)'},
                {'name': 'Work/Sent', 'attributes': '(\\hasnochildren)'}
            ]
        }
        url = 'http://127.0.0.1:%d/tests/html_preview.html' % server.server_port
        if args.serve:
            print(url, flush=True)
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass
            return 0
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            with tempfile.TemporaryDirectory(prefix='email-preview-browser-') as profile:
                result = subprocess.run([
                    executable, '--headless', '--no-first-run', '--disable-background-networking',
                    '--user-data-dir=' + profile, '--dump-dom', '--virtual-time-budget=5000', url
                ], capture_output=True, encoding='utf-8', errors='replace', timeout=90)
            report = re.search(r'<pre id="results" data-status="([^"]+)">(.*?)</pre>', result.stdout, re.S)
            if report:
                print(html.unescape(report[2]))
            else:
                print(result.stdout[-4000:] or result.stderr[-4000:])
            if result.returncode or not report or report[1] != 'passed' or server.forbidden:
                print('FAIL: HTML preview browser checks did not pass', server.forbidden)
                return 1
            print('ALL HTML PREVIEW CHECKS PASSED')
            return 0
        finally:
            server.shutdown()


if __name__ == '__main__':
    raise SystemExit(main())
