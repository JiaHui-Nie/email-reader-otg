"""Check actual HTML preview layout and isolation in an installed Chromium browser."""
import argparse
import base64
import copy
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
import urllib.parse

ROOT = Path(__file__).resolve().parents[1]
PIXEL_GIF = base64.b64decode('R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7')


def account_capabilities(protocol):
    if protocol == 'pop3':
        return {'protocol': 'pop3', 'search': False, 'folders': False, 'seen': False, 'push': False}
    return {'protocol': 'imap', 'search': True, 'folders': True, 'seen': True, 'push': True}


def default_settings(port):
    return {
        'http': {'port': port, 'allow_remote': False, 'access_password_set': False,
                 'bind': '0.0.0.0', 'open_browser': False},
        'accounts': [{
            'section': 'imap', 'name': '', 'protocol': 'imap', 'capabilities': account_capabilities('imap'),
            'account': 'demo@example.test', 'password_set': True,
            'mailbox': 'INBOX', 'server': 'imap.example.test', 'port': 993, 'security': 'ssl',
            'proxy': '', 'refresh_interval': 30, 'max_message_mb': 5,
            'max_attachment_mb': 10, 'timeout': 20, 'load_remote_images': False, 'idle': False,
            'high_fidelity': False, 'ready': True
        }]
    }


def default_notify_accounts():
    return {
        'imap': [
            {'uid': '102', 'subject': '第二封邮件', 'from': 'Other <other@example.test>',
             'date': 'Fri, 11 Dec 2026 11:00:00 +0800', 'seen': False},
            {'uid': '101', 'subject': '可下载的测试邮件', 'from': 'Sender <sender@example.test>',
             'date': 'Fri, 11 Dec 2026 10:00:00 +0800', 'seen': True},
        ]
    }


def work_account():
    return {
        'section': 'imap.Work', 'name': 'Work', 'protocol': 'imap', 'capabilities': account_capabilities('imap'),
        'account': 'work@example.test', 'password_set': True,
        'mailbox': 'INBOX', 'server': 'imap.example.test', 'port': 993, 'security': 'ssl',
        'proxy': '', 'refresh_interval': 30, 'max_message_mb': 5, 'max_attachment_mb': 10,
        'timeout': 20, 'load_remote_images': False, 'idle': False, 'high_fidelity': False, 'ready': True
    }


class PreviewHandler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT), **kwargs)

    def send_json(self, status, data):
        body = json.dumps(data).encode('utf-8')
        self.send_response(status)
        self.send_header('Content-Type', 'application/json; charset=utf-8')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        path = self.path.split('?', 1)[0]
        seen_match = re.fullmatch(r'/api/message/([0-9]{1,10})/seen', path)
        if seen_match:
            length = int(self.headers.get('Content-Length') or 0)
            try:
                payload = json.loads(self.rfile.read(length).decode('utf-8'))
            except (ValueError, UnicodeDecodeError):
                self.send_json(400, {'error': 'Invalid read state'})
                return
            uid = seen_match[1]
            self.server.seen_requests.append({'path': self.path, 'body': payload})
            if self.server.seen_fail:
                self.send_json(502, {'error': 'IMAP command rejected: STORE denied'})
                return
            if not isinstance(payload, dict) or not isinstance(payload.get('seen'), bool):
                self.send_json(400, {'error': 'Invalid read state'})
                return
            self.server.seen_state[uid] = payload['seen']
            self.send_json(200, {'ok': True, 'uid': uid, 'seen': payload['seen']})
            return
        if path != '/api/settings':
            self.send_error(404)
            return
        length = int(self.headers.get('Content-Length') or 0)
        try:
            payload = json.loads(self.rfile.read(length).decode('utf-8'))
        except (ValueError, UnicodeDecodeError):
            self.send_json(400, {'error': 'Invalid settings request'})
            return
        self.server.posted_settings.append(payload)
        settings = copy.deepcopy(self.server.settings)
        try:
            http = payload.get('http') or {}
            port = int(str(http.get('port', '')).strip())
            if not 1 <= port <= 65535:
                raise ValueError('port')
            accounts = []
            old_accounts = {entry['section'].lower(): entry for entry in settings['accounts']}
            for item in payload.get('accounts') or []:
                if not re.fullmatch(r'(?:imap|pop3)(?:[._-][A-Za-z0-9._-]+)?', str(item.get('section', '')), re.I):
                    raise ValueError('section')
                section = item['section']
                protocol = str(item.get('protocol', 'imap')).strip().lower()
                if protocol not in ('imap', 'pop3'):
                    raise ValueError('protocol')
                base = copy.deepcopy(old_accounts.get(section.lower(), {}))
                base.update({
                    'section': section,
                    'protocol': protocol,
                    'capabilities': account_capabilities(protocol),
                    'name': '' if section.lower() in ('imap', 'pop3') else (section[5:] if section.lower().startswith(('imap.', 'imap_', 'imap-', 'pop3.', 'pop3_', 'pop3-')) else ''),
                    'account': str(item.get('account', '')).strip(),
                    'server': str(item.get('server', '')).strip(),
                    'port': int(str(item.get('port', '')).strip()),
                    'security': str(item.get('security', 'ssl')),
                    'proxy': str(item.get('proxy', '')).strip(),
                    'mailbox': str(item.get('mailbox', 'INBOX')).strip() or 'INBOX',
                    'refresh_interval': int(str(item.get('refresh_interval', '')).strip()),
                    'max_message_mb': int(str(item.get('max_message_mb', '')).strip()),
                    'max_attachment_mb': int(str(item.get('max_attachment_mb', '')).strip()),
                    'timeout': int(str(item.get('timeout', '')).strip()),
                    'load_remote_images': item.get('load_remote_images') == 'true',
                    'high_fidelity': item.get('high_fidelity') == 'true',
                    'idle': protocol != 'pop3' and item.get('idle') == 'true'
                })
                if item.get('password'):
                    base['password_set'] = True
                accounts.append(base)
        except (TypeError, ValueError, AttributeError, KeyError) as error:
            message = str(error)
            if message in ('port', 'section', 'protocol'):
                message = {'port': 'port must be between 1 and 65535',
                           'section': 'Invalid account section',
                           'protocol': 'protocol must be imap or pop3'}[message]
            else:
                message = 'Invalid settings value: ' + message
            self.send_json(400, {'error': message})
            return
        before = settings['http']
        allow_remote = http.get('allow_remote') == 'true'
        bind = str(http.get('bind', '')).strip()
        changed = port != before['port'] or allow_remote != before['allow_remote'] or bind != before['bind']
        settings['http'] = {'port': port, 'allow_remote': allow_remote,
                            'access_password_set': before['access_password_set'] or bool(http.get('access_password')),
                            'bind': bind, 'open_browser': http.get('open_browser') == 'true'}
        settings['accounts'] = accounts
        self.server.settings = settings
        self.send_json(200, {'ok': True, 'listen_changed': changed, 'port': port, 'settings': settings})


    def messages_payload(self, params):
        server = self.server
        limit_text = (params.get('limit') or [''])[0]
        try:
            limit = int(limit_text) if limit_text else 50
        except ValueError:
            self.send_json(400, {'error': 'Invalid page limit'})
            return None
        if limit < 1 or limit > 500:
            self.send_json(400, {'error': 'Invalid page limit'})
            return None
        before_text = (params.get('before_uid') or [''])[0]
        before = None
        if before_text:
            if not before_text.isdigit():
                self.send_json(400, {'error': 'Invalid before_uid'})
                return None
            before = int(before_text)
        query = (params.get('q') or [''])[0]
        mailbox = (params.get('mailbox') or ['INBOX'])[0]
        section = (params.get('section') or ['imap'])[0]
        account = next((item for item in server.settings['accounts'] if item['section'].lower() == section.lower()),
                       server.settings['accounts'][0] if server.settings['accounts'] else {})
        protocol = account.get('protocol', 'imap')
        capabilities = account.get('capabilities') or account_capabilities(protocol)
        if protocol == 'pop3':
            mailbox = 'INBOX'
            query = ''
        seen = server.seen_state
        if server.paged_mode:
            # 120 messages (uids 320..201, newest first); uid 320..201 have known subjects for search.
            uids = list(range(320, 200, -1))
            if query:
                uids = [uid for uid in uids if query.lower() in ('批量邮件 %d' % uid).lower()]
            def make(uid):
                return {'uid': str(uid), 'subject': '批量邮件 %d' % uid,
                        'from': 'Bulk %d <bulk%d@example.test>' % (uid, uid), 'sender': '',
                        'to': 'demo@example.test', 'date': 'Fri, 11 Dec 2026 11:00:00 +0800',
                        'seen': seen.get(str(uid), uid % 2 == 0), 'size': 1000 + uid}
        else:
            uids = [101, 102]
            def make(uid):
                if uid == 101:
                    return {'uid': '101', 'subject': '可下载的测试邮件', 'from': 'Sender <sender@example.test>',
                            'sender': '', 'to': 'demo@example.test', 'date': 'Fri, 11 Dec 2026 10:00:00 +0800',
                            'seen': seen.get('101', True), 'size': 1234}
                return {'uid': '102', 'subject': '第二封邮件', 'from': 'Other <other@example.test>',
                        'sender': '', 'to': 'demo@example.test', 'date': 'Fri, 11 Dec 2026 11:00:00 +0800',
                        'seen': seen.get('102', False), 'size': 567}
        if before is not None:
            if server.fail_more:
                self.send_json(502, {'error': 'Simulated page load failure'})
                return None
            older = [uid for uid in uids if uid < before]
        else:
            older = uids
        page = older[:limit]
        return {'configured': True, 'total': len(uids), 'has_more': len(older) > len(page),
                'messages': [make(uid) for uid in page], 'account': account.get('account', 'demo@example.test'),
                'section': section, 'protocol': protocol, 'capabilities': capabilities,
                'mailbox': mailbox, 'query': query,
                'refresh_interval': 30, 'refreshing': False, 'error': '',
                'accounts': server.settings['accounts'],
                'last_success': '2026-12-26 10:00:00'}

    def do_GET(self):
        path = self.path.split('?', 1)[0]
        if path.startswith('/forbidden/'):
            self.server.forbidden.append(self.path)
            self.send_error(404)
            return
        if path == '/api/ping':
            self.server.pings += 1
            self.send_response(200)
            self.send_header('Content-Type', 'image/gif')
            self.send_header('Cache-Control', 'no-store')
            self.send_header('Content-Length', str(len(PIXEL_GIF)))
            self.end_headers()
            self.wfile.write(PIXEL_GIF)
            return
        if path == '/api/settings':
            self.send_json(200, self.server.settings)
            return
        if path == '/test-settings':
            self.send_json(200, {'posted': self.server.posted_settings, 'pings': self.server.pings})
            return
        if path == '/test-downloads':
            self.send_json(200, {'raw': self.server.raw_requests})
            return
        if path == '/test-seen':
            query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
            if 'fail' in query:
                self.server.seen_fail = query['fail'][0] == '1'
            self.send_json(200, {'requests': self.server.seen_requests,
                                 'state': self.server.seen_state, 'fail': self.server.seen_fail})
            return
        if path.startswith('/api/raw/'):
            self.server.raw_requests.append(self.path)
            uid = path.rsplit('/', 1)[-1]
            body = ('From: sender@example.test\r\nTo: demo@example.test\r\nSubject: Test %s\r\n\r\nBody' % uid).encode('utf-8')
            self.send_response(200)
            self.send_header('Content-Type', 'message/rfc822')
            self.send_header('Content-Disposition', 'attachment; filename="message-%s.eml"' % uid)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if path.startswith('/api/message/'):
            self.server.message_requests.append(self.path)
            uid = path.rsplit('/', 1)[-1]
            self.send_json(200, {'uid': uid, 'subject': '测试邮件 ' + uid, 'from': 'Sender <sender@example.test>',
                                 'sender': '', 'to': 'demo@example.test', 'date': 'Fri, 11 Dec 2026 10:00:00 +0800',
                                 'text': '正文内容', 'html': '', 'images': [], 'attachments': [],
                                 'load_remote_images': False, 'high_fidelity': False})
            return
        if path == '/test-protocol':
            query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
            protocol = (query.get('protocol') or ['imap'])[0]
            account = self.server.settings['accounts'][0]
            account['protocol'] = protocol
            account['capabilities'] = account_capabilities(protocol)
            account['port'] = 995 if protocol == 'pop3' else 993
            account['idle'] = False
            self.server.folders = (
                {'section': 'imap', 'delimiter': '', 'folders': [{'name': 'INBOX', 'attributes': ''}]}
                if protocol == 'pop3' else self.server.imap_folders)
            self.send_json(200, {'protocol': protocol})
            return
        if path == '/test-messages':
            query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
            if 'mode' in query:
                self.server.paged_mode = query['mode'][0] == 'paged'
            if 'fail_more' in query:
                self.server.fail_more = query['fail_more'][0] == '1'
            self.send_json(200, {'paged': self.server.paged_mode, 'fail_more': self.server.fail_more})
            return
        if path == '/test-notifications':
            query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
            if 'reset' in query:
                self.server.notify_accounts = default_notify_accounts()
                self.server.notify_fail = False
                self.server.settings['accounts'] = [
                    account for account in self.server.settings['accounts'] if account['section'] != 'imap.Work']
            if 'multi' in query:
                self.server.notify_accounts.setdefault('imap.Work', [
                    {'uid': '901', 'subject': 'project plan', 'from': 'Boss <boss@example.test>',
                     'date': 'Fri, 11 Dec 2026 09:00:00 +0800', 'seen': False}
                ])
                if not any(account['section'] == 'imap.Work' for account in self.server.settings['accounts']):
                    self.server.settings['accounts'].append(work_account())
            if 'add_section' in query and ('add_uid' in query or 'add_uids' in query):
                section = query['add_section'][0]
                uids = query['add_uids'][0].split(',') if 'add_uids' in query else [query['add_uid'][0]]
                for uid in uids:
                    self.server.notify_accounts.setdefault(section, []).insert(0, {
                        'uid': uid,
                        'subject': query.get('add_subject', ['New mail ' + uid])[0],
                        'from': query.get('add_from', ['New Sender <new@example.test>'])[0],
                        'date': 'Fri, 11 Dec 2026 13:00:00 +0800', 'seen': False
                    })
            if 'fail' in query:
                self.server.notify_fail = query['fail'][0] == '1'
            self.send_json(200, {
                'requests': len(self.server.notify_requests),
                'message_requests': self.server.message_requests,
                'accounts': list(self.server.notify_accounts)
            })
            return
        if path == '/api/notifications':
            self.server.notify_requests.append(self.path)
            if self.server.notify_fail:
                self.send_json(502, {'error': 'Simulated notifications failure'})
                return
            accounts = []
            for section, messages in self.server.notify_accounts.items():
                base = next((account for account in self.server.settings['accounts']
                             if account['section'] == section), {})
                accounts.append({
                    'section': section,
                    'name': base.get('name', '') or (section[5:] if section.lower().startswith('imap.') else ''),
                    'account': base.get('account', 'demo@example.test'),
                    'mailbox': base.get('mailbox', 'INBOX'),
                    'total': len(messages), 'error': '',
                    'messages': messages[:5]
                })
            self.send_json(200, {'accounts': accounts})
            return
        if path == '/api/messages':
            payload = self.messages_payload(urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query))
            if payload is not None:
                self.send_json(200, payload)
            return
        if path in ('/test-requests', '/api/folders'):
            data = self.server.folders if path == '/api/folders' else self.server.forbidden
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
        server.posted_settings = []
        server.pings = 0
        server.raw_requests = []
        server.seen_requests = []
        server.seen_state = {'101': True, '102': False}
        server.seen_fail = False
        server.paged_mode = False
        server.fail_more = False
        server.notify_requests = []
        server.message_requests = []
        server.notify_fail = False
        server.notify_accounts = default_notify_accounts()
        server.settings = default_settings(server.server_port)
        # 文件夹测试数据：特殊用途属性、名称回退、多级 "/" 路径与 modified UTF-7 编码名称
        server.imap_folders = server.folders = {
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
                    '--user-data-dir=' + profile, '--dump-dom', '--virtual-time-budget=25000', url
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
