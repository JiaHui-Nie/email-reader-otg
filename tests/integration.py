"""Exercise the compiled application and libcurl against a disposable local IMAP server."""
import argparse
import base64
import concurrent.futures
import email
import email.policy
from email.message import EmailMessage
from email.header import Header
import http.client
import json
import os
from pathlib import Path
import re
import select
import shlex
import socket
import socketserver
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib

ROOT = Path(__file__).resolve().parents[1]
TEST_PASSWORD = 'test pass:#=;"\\end'
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def sample_image():
    def chunk(kind, data):
        return struct.pack('!I', len(data)) + kind + data + struct.pack('!I', zlib.crc32(kind + data) & 0xffffffff)
    width, height = 240, 64
    row = b'\x00' + b'\x24\x69\xb4' * 80 + b'\x45\xb0\x88' * 80 + b'\xf0\xb4\x4c' * 80
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('!2I5B', width, height, 8, 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(row * height)) + chunk(b'IEND', b''))


PNG_BYTES = sample_image()


def sample_message(remote_image_url='https://tracking.invalid/pixel'):
    message = EmailMessage(policy=email.policy.SMTP)
    message['From'] = '示例发件人 <sender@example.test>'
    message['To'] = 'reader@example.test'
    message['Subject'] = '中文测试：欢迎使用本地邮箱'
    message['Date'] = 'Fri, 11 Dec 2026 10:00:00 +0800'
    message.set_content('你好，这是纯文本正文。\n第二行：自动刷新可用。', charset='utf-8', cte='base64')
    message.add_alternative('<h2>你好，HTML 邮件</h2><p>这是网页正文。</p>'
                            '<p>内嵌图片（CID）：<br><img src="cid:preview%%40email.test" alt="CID 内嵌图片" onerror="window.top.mailScriptExecuted=true"></p>'
                            '<p>内嵌图片（Content-Location）：<br><img src="images/logo.png" alt="位置引用图片"></p>'
                            '<p>原始二进制图片：<br><img src="cid:binary@email.test" alt="二进制图片"></p>'
                            '<p>外链图片：<br><img src="%s" alt="外链图片"></p>'
                            '<script>window.top.mailScriptExecuted = true</script>'
                            '<a href="https://example.test">链接文字</a>' % remote_image_url,
                            subtype='html', charset='utf-8', cte='quoted-printable')
    html = message.get_payload()[1]
    html.add_related(PNG_BYTES, maintype='image', subtype='png', cid='<preview@email.test>', filename='inline.png', disposition='inline')
    html.add_related(PNG_BYTES, maintype='image', subtype='png', filename='logo.png', disposition='inline', cte='quoted-printable')
    html.get_payload()[-1]['Content-Location'] = 'images/logo.png'
    binary_placeholder = b'EMAIL_BINARY_IMAGE_PLACEHOLDER'
    html.add_related(binary_placeholder, maintype='image', subtype='png', cid='<binary@email.test>', disposition='inline', cte='binary')
    message.add_attachment(b'not downloaded by the browser', maintype='application', subtype='octet-stream', filename='example.txt')
    # The SMTP generator normalizes line endings even in binary MIME parts.
    return message.as_bytes().replace(binary_placeholder, PNG_BYTES)


def searchable_text(raw):
    """Approximate IMAP SEARCH TEXT over decoded headers and text parts."""
    try:
        msg = email.message_from_bytes(raw, policy=email.policy.default)
        parts = [str(msg.get('subject', '')), str(msg.get('from', '')), str(msg.get('to', ''))]
        for part in msg.walk():
            if part.get_content_maintype() == 'text':
                try:
                    parts.append(part.get_content())
                except Exception:
                    parts.append(part.get_payload(decode=True).decode('utf-8', 'replace'))
        return '\n'.join(parts).lower()
    except Exception:
        return raw.decode('utf-8', 'replace').lower()


def raw_part_literal(part):
    encoding = (part.get('Content-Transfer-Encoding') or '7bit').strip().lower()
    if encoding in ('base64', 'quoted-printable', '7bit', '8bit'):
        payload = part.get_payload(decode=False)
        if isinstance(payload, str):
            try:
                return payload.encode('ascii')
            except UnicodeEncodeError:
                pass
    payload = part.get_payload(decode=True)
    return payload if isinstance(payload, bytes) else b''


def mime_parts(raw):
    """Split a raw message into IMAP-numbered leaf parts using the same numbering as BODYSTRUCTURE."""
    root = email.message_from_bytes(raw, policy=email.policy.compat32)
    parts = {}

    def walk(part, section):
        if part.is_multipart():
            for index, child in enumerate(part.get_payload(), 1):
                walk(child, (section + '.' if section else '') + str(index))
        else:
            parts[section or '1'] = (part, raw_part_literal(part))

    walk(root, '')
    return root, parts


def imap_quote(value):
    return '"' + str(value).replace('\\', '\\\\').replace('"', '\\"') + '"'


def header_parameters(part, header):
    """Keep raw parameter tokens (including RFC 2231 filename* / filename*0*) like real IMAP servers may."""
    value = part.get(header) or ''
    items, current, quoted, escape = [], '', False, False
    for ch in str(value):
        if escape:
            current += ch
            escape = False
            continue
        if ch == '\\' and quoted:
            escape = True
            current += ch
            continue
        if ch == '"':
            quoted = not quoted
            current += ch
            continue
        if ch == ';' and not quoted:
            items.append(current)
            current = ''
            continue
        current += ch
    items.append(current)
    main = items[0].strip()
    params = []
    for item in items[1:]:
        if '=' not in item:
            continue
        key, val = item.split('=', 1)
        key, val = key.strip(), val.strip()
        if len(val) >= 2 and val.startswith('"') and val.endswith('"'):
            val = val[1:-1].replace('\\"', '"').replace('\\\\', '\\')
        if key:
            params.append((key, val))
    return params, main


def body_param_list(params):
    if not params:
        return 'NIL'
    flat = []
    for key, value in params:
        flat += [imap_quote(key.upper()), imap_quote(value)]
    return '(' + ' '.join(flat) + ')'


def body_structure(raw, size_overrides=None):
    """Build an IMAP BODYSTRUCTURE string for a raw RFC 822 message."""
    root, _ = mime_parts(raw)

    def build(part, section):
        if part.is_multipart():
            children = [build(child, (section + '.' if section else '') + str(index))
                        for index, child in enumerate(part.get_payload(), 1)]
            return '(%s %s)' % (' '.join(children), imap_quote(part.get_content_subtype().upper()))
        ct_params, _ = header_parameters(part, 'content-type')
        cid = (part.get('Content-ID') or '').strip()
        encoding = (part.get('Content-Transfer-Encoding') or '7bit').strip().upper()
        literal = raw_part_literal(part)
        size = len(literal)
        if size_overrides and (section or '1') in size_overrides:
            size = size_overrides[section or '1']
        dsp_params, disposition = header_parameters(part, 'content-disposition')
        dsp = '(%s %s)' % (imap_quote(disposition.upper()), body_param_list(dsp_params)) if disposition else 'NIL'
        location = (part.get('Content-Location') or '').strip()
        fields = [imap_quote(part.get_content_maintype().upper()), imap_quote(part.get_content_subtype().upper()),
                  body_param_list(ct_params), imap_quote(cid) if cid else 'NIL', 'NIL', imap_quote(encoding), str(size)]
        if part.get_content_maintype().lower() == 'text':
            fields.append(str(literal.count(b'\n') or 1))
        fields += ['NIL', dsp, 'NIL', imap_quote(location) if location else 'NIL']
        return '(' + ' '.join(fields) + ')'

    return build(root, '')


def rfc2231_message():
    return (b'From: files@example.test\r\nTo: reader@example.test\r\nSubject: RFC 2231 attachments\r\n'
            b'Date: Fri, 11 Dec 2026 11:00:00 +0800\r\nMIME-Version: 1.0\r\n'
            b'Content-Type: multipart/mixed; boundary="BOUND"\r\n\r\n'
            b'--BOUND\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Transfer-Encoding: 8bit\r\n\r\n'
            + '见附件。'.encode('utf-8') + b'\r\n'
            b'--BOUND\r\nContent-Type: application/pdf\r\nContent-Transfer-Encoding: base64\r\n'
            b'Content-Disposition: attachment; filename="fallback.pdf"; filename*=UTF-8\'\'%E4%B8%AD%E6%96%87%E6%8A%A5%E5%91%8A.pdf\r\n\r\n'
            b'JVBERi0xLjQK\r\n'
            b'--BOUND\r\nContent-Type: application/octet-stream\r\nContent-Transfer-Encoding: base64\r\n'
            b'Content-Disposition: attachment;\r\n filename*0*=UTF-8\'\'%E9%95%BF%E6%96%87%E4%BB%B6%E5%90%8D;\r\n filename*1*=%E5%88%86%E6%AE%B5.bin\r\n\r\n'
            b'QUJDREVGRw==\r\n'
            b'--BOUND--\r\n')


class MailState:
    def __init__(self, remote_image_url='https://tracking.invalid/pixel'):
        self.lock = threading.Lock()
        self.messages = {101: sample_message(remote_image_url)}
        self.commands = []
        self.searches = 0
        self.fail_login = False
        self.seen = set()
        self.fetch_chunk_size = 0
        self.fail_fetch_completion = False
        self.fail_store = False
        self.reported_sizes = {}
        self.search_delay = 0.0
        self.logins = 0
        self.force_disconnect = False
        self.delete_after_search = False
        self.noop_drain_size = 0
        self.folder_messages = {}
        self.fetched_parts = []
        self.idle_supported = False
        self.idle_events = {}


class MockImap(socketserver.StreamRequestHandler):
    def send(self, data):
        self.wfile.write(data if isinstance(data, bytes) else data.encode('ascii'))
        self.wfile.flush()

    def handle(self):
        state = self.server.state
        self.mailbox = 'INBOX'
        # Long enough that idle connections kept alive by libcurl are not closed
        # mid-test: login counts assert connection reuse, not this timeout.
        self.request.settimeout(120)
        self.send('* OK local integration-test IMAP\r\n')
        try:
            while True:
                raw = self.rfile.readline(65536)
                if not raw:
                    break
                line = raw.decode('utf-8').rstrip('\r\n')
                tag, command = line.split(' ', 1)
                upper = command.upper()
                with state.lock:
                    disconnect = state.force_disconnect
                    state.force_disconnect = False
                    if not upper.startswith('LOGIN '):
                        state.commands.append(command)
                if disconnect:
                    break
                if upper == 'CAPABILITY':
                    with state.lock:
                        caps = 'IMAP4rev1 UIDPLUS' + (' IDLE' if state.idle_supported else '')
                    self.send('* CAPABILITY ' + caps + '\r\n' + tag + ' OK CAPABILITY completed\r\n')
                elif upper.startswith('LOGIN '):
                    parts = shlex.split(command)
                    if len(parts) != 3 or parts[1] != 'reader@example.test' or parts[2] != TEST_PASSWORD or state.fail_login:
                        self.send(tag + ' NO [AUTHENTICATIONFAILED] Invalid credentials\r\n')
                    else:
                        with state.lock:
                            state.logins += 1
                        self.send(tag + ' OK LOGIN completed\r\n')
                elif upper.startswith(('SELECT ', 'EXAMINE ')):
                    self.mailbox = command.split(' ', 1)[1].strip('"')
                    with state.lock:
                        count = len(state.folder_messages.get(self.mailbox, state.messages if self.mailbox == 'INBOX' else {}))
                    self.send('* FLAGS (\\Seen)\r\n* %d EXISTS\r\n* OK [UIDVALIDITY 42] Stable UIDs\r\n%s OK [READ-WRITE] SELECT completed\r\n' % (count, tag))
                elif upper.startswith('LIST '):
                    self.send('* LIST (\\HasNoChildren) "/" "INBOX"\r\n'
                              '* LIST (\\HasNoChildren \\Sent) "/" "Sent"\r\n'
                              '* LIST (\\HasNoChildren) "/" "Drafts"\r\n'
                              '* LIST (\\HasNoChildren \\Trash) "/" "Trash"\r\n'
                              '* LIST (\\HasNoChildren \\Junk) "/" "Junk"\r\n'
                              '* LIST (\\Noselect \\HasChildren) "/" "Work"\r\n'
                              '* LIST (\\HasNoChildren) "/" "Work/Projects"\r\n'
                              '* LIST (\\HasNoChildren) "/" "Work/Projects/2026"\r\n'
                              '* LIST (\\HasNoChildren) "/" "&XfJSIJZkkK5O9g-"\r\n'
                              + tag + ' OK LIST completed\r\n')
                elif upper == 'UID SEARCH ALL':
                    delay = self.server.state.search_delay
                    if delay:
                        time.sleep(delay)
                    with state.lock:
                        state.searches += 1
                        active = state.folder_messages.get(self.mailbox, state.messages if self.mailbox == 'INBOX' else {})
                        ids = sorted(active)
                    self.send('* SEARCH' + ''.join(' ' + str(uid) for uid in ids) + '\r\n' + tag + ' OK SEARCH completed\r\n')
                    with state.lock:
                        if state.delete_after_search:
                            state.messages.clear()
                            state.delete_after_search = False
                elif upper.startswith('UID SEARCH CHARSET UTF-8 '):
                    terms = re.findall(r'"((?:\\.|[^"\\])*)"', command)
                    query = terms[0].replace('\\"', '"').replace('\\\\', '\\') if terms else ''
                    with state.lock:
                        state.searches += 1
                        active = state.folder_messages.get(self.mailbox, state.messages if self.mailbox == 'INBOX' else {})
                        ids = sorted(uid for uid, message in active.items()
                                     if query.lower() in searchable_text(message))
                    self.send('* SEARCH' + ''.join(' ' + str(uid) for uid in ids) + '\r\n' + tag + ' OK SEARCH completed\r\n')
                elif upper.startswith('UID STORE '):
                    match = re.fullmatch(r'UID STORE ([0-9]+) ([+-])FLAGS(?:\.SILENT)? \(([^)]*)\)', command, re.I)
                    if not match:
                        self.send(tag + ' BAD Unsupported STORE syntax\r\n')
                    else:
                        uid, mode, flag_text = int(match[1]), match[2], match[3]
                        flags = {flag.lower() for flag in flag_text.split()}
                        with state.lock:
                            active = state.folder_messages.get(self.mailbox, state.messages if self.mailbox == 'INBOX' else {})
                            fail_store = state.fail_store
                            if not fail_store and uid in active and '\\seen' in flags:
                                if mode == '+':
                                    state.seen.add(uid)
                                else:
                                    state.seen.discard(uid)
                        self.send(tag + (' NO STORE rejected\r\n' if fail_store else ' OK STORE completed\r\n'))
                elif upper.startswith('UID FETCH '):
                    fields = command.split(' ', 3)
                    wanted = {int(uid) for uid in fields[2].split(',')}
                    with state.lock:
                        active = state.folder_messages.get(self.mailbox, state.messages if self.mailbox == 'INBOX' else {})
                        messages = sorted(active.items())
                        chunk_size = state.fetch_chunk_size
                        fail_completion = state.fail_fetch_completion and 'BODY.PEEK[' in upper
                    if 'BODYSTRUCTURE' in upper and 'BODY.PEEK[' not in upper:
                        response = []
                        for sequence, (uid, message) in enumerate(messages, 1):
                            if uid not in wanted:
                                continue
                            with state.lock:
                                override = state.reported_sizes.get(uid)
                            sizes = {'1': override} if override is not None else None
                            response.append('* %d FETCH (UID %d BODYSTRUCTURE %s)\r\n'
                                            % (sequence, uid, body_structure(message, sizes)))
                        response.append(tag + ' OK FETCH completed\r\n')
                        self.send(''.join(response))
                        continue
                    sections = re.findall(r'BODY\.PEEK\[([0-9]+(?:\.[0-9]+)*)\]', upper)
                    want_headers = 'BODY.PEEK[HEADER.FIELDS' in upper
                    want_full = 'BODY.PEEK[]' in upper
                    response = []
                    for sequence, (uid, message) in enumerate(messages, 1):
                        if uid not in wanted:
                            continue
                        with state.lock:
                            if 'BODY[' in upper and 'BODY.PEEK[' not in upper:
                                state.seen.add(uid)
                            flags = '\\Seen' if uid in state.seen else ''
                            reported_size = state.reported_sizes.get(uid, len(message))
                        if not (want_headers or want_full or sections):
                            response.append(('* %d FETCH (RFC822.SIZE %d UID %d)\r\n' % (sequence, reported_size, uid)).encode('ascii'))
                            continue
                        # UID after the literals tests metadata parsing independently of field order.
                        response.append(('* %d FETCH (FLAGS (%s) RFC822.SIZE %d' % (sequence, flags, reported_size)).encode('ascii'))
                        if want_full:
                            response.append((' BODY[] {%d}\r\n' % len(message)).encode('ascii'))
                            response.append(message)
                        if want_headers:
                            literal = message.split(b'\r\n\r\n', 1)[0] + b'\r\n\r\n'
                            response.append((' BODY[HEADER.FIELDS (DATE FROM TO SUBJECT SENDER)] {%d}\r\n' % len(literal)).encode('ascii'))
                            response.append(literal)
                        for section in sections:
                            parts = mime_parts(message)[1]
                            if section not in parts:
                                continue
                            literal = parts[section][1]
                            with state.lock:
                                state.fetched_parts.append((uid, section))
                            response.append((' BODY[%s] {%d}\r\n' % (section, len(literal))).encode('ascii'))
                            response.append(literal)
                        response.append((' UID %d)\r\n' % uid).encode('ascii'))
                    response.append((tag + (' NO FETCH rejected\r\n' if fail_completion else ' OK FETCH completed\r\n')).encode('ascii'))
                    payload = b''.join(response)
                    for offset in range(0, len(payload), chunk_size or len(payload)):
                        self.send(payload[offset:offset + chunk_size] if chunk_size else payload)
                        if chunk_size:
                            time.sleep(0.003)
                elif upper == 'NOOP':
                    with state.lock:
                        drain = state.noop_drain_size
                    if drain:
                        line = '* OK [DRAIN] ' + 'x' * 1000 + '\r\n'
                        self.send(line * (drain // len(line)))
                    self.send(tag + ' OK NOOP completed\r\n')
                elif upper == 'IDLE' and state.idle_supported:
                    self.send('+ idling\r\n')
                    deadline = time.time() + 60
                    disconnected = False
                    while time.time() < deadline:
                        with state.lock:
                            events = state.idle_events.get(self.mailbox, [])
                            state.idle_events[self.mailbox] = []
                        for event in events:
                            self.send(event)
                        readable, _, _ = select.select([self.connection], [], [], 0.05)
                        if not readable:
                            continue
                        incoming = self.connection.recv(4096)
                        if not incoming:
                            disconnected = True
                            break
                        text = incoming.decode('ascii', 'replace')
                        with state.lock:
                            state.commands.append(text.strip())
                        if 'DONE' in text.upper():
                            self.send(tag + ' OK IDLE terminated\r\n')
                            break
                    if disconnected:
                        break
                elif upper == 'LOGOUT':
                    self.send('* BYE closing\r\n' + tag + ' OK LOGOUT completed\r\n')
                    break
                else:
                    self.send(tag + ' BAD Unsupported test command\r\n')
        except (OSError, ValueError):
            pass


class ImapServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


class ProxyHandler(socketserver.StreamRequestHandler):
    def handle(self):
        request_line = self.rfile.readline(8192)
        if not request_line.startswith(b'CONNECT '):
            return
        target = request_line.split()[1].decode('ascii', 'replace')
        while True:
            header = self.rfile.readline(8192)
            if not header or header in (b'\r\n', b'\n'):
                break
        try:
            upstream = socket.create_connection(('127.0.0.1', self.server.imap_port), timeout=5)
        except (OSError, ValueError):
            self.wfile.write(b'HTTP/1.1 502 Bad Gateway\r\n\r\n')
            return
        with upstream:
            self.server.connections.append(target)
            self.wfile.write(b'HTTP/1.1 200 Connection Established\r\n\r\n')
            self.wfile.flush()
            try:
                while True:
                    readable, _, _ = select.select([self.request, upstream], [], [], 10)
                    if not readable:
                        break
                    for sock in readable:
                        data = sock.recv(65536)
                        if not data:
                            return
                        (upstream if sock is self.request else self.request).sendall(data)
            except OSError:
                pass


class ProxyServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def unused_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def request(port, path='/api/messages', method='GET', headers=None, body=None):
    data = body if body is not None else (b'' if method == 'POST' else None)
    if isinstance(data, str):
        data = data.encode('utf-8')
    req = urllib.request.Request('http://127.0.0.1:%d%s' % (port, path), data=data, method=method, headers=headers or {})
    try:
        response = OPENER.open(req, timeout=12)
    except urllib.error.HTTPError as error:
        response = error
    with response:
        body = response.read().decode('utf-8')
        return response.status, json.loads(body) if 'json' in response.headers.get('Content-Type', '') else body


def until(callback, description, timeout=20):
    deadline = time.monotonic() + timeout
    last_error = None
    while time.monotonic() < deadline:
        try:
            value = callback()
            if value:
                return value
        except (OSError, ValueError, urllib.error.URLError) as error:
            last_error = error
        time.sleep(0.1)
    raise AssertionError('Timed out: %s; %s' % (description, last_error))


def http_section(port, **overrides):
    values = {
        'port': str(port), 'allow_remote': 'false', 'access_password': '',
        'bind': '0.0.0.0', 'open_browser': 'false',
    }
    values.update(overrides)
    return '[http]\n' + ''.join('%s = %s\n' % item for item in values.items())


def account_section(name, port, **overrides):
    values = {
        'server': '127.0.0.1', 'port': str(port), 'username': 'reader@example.test',
        'password': TEST_PASSWORD, 'security': 'none', 'proxy': '', 'mailbox': 'INBOX',
        'refresh_interval': '1', 'max_message_mb': '1', 'max_attachment_mb': '50',
        'timeout': '5', 'load_remote_images': 'false', 'high_fidelity': 'false', 'idle': 'false',
    }
    values.update(overrides)
    return '[%s]\n' % name + ''.join('%s = %s\n' % item for item in values.items())


def write_config(path, imap_port, http_port, configured=True):
    text = account_section('imap', imap_port,
                           server='127.0.0.1' if configured else '',
                           username='reader@example.test' if configured else '',
                           password=TEST_PASSWORD if configured else '') + '\n' + http_section(http_port)
    path.write_text(text, encoding='utf-8-sig')


def find_executable(value=None):
    if value:
        path = Path(value).resolve()
        if not path.is_file():
            raise FileNotFoundError('Application not found: %s' % path)
        return path
    name = 'email.exe' if os.name == 'nt' else 'email'
    for directory in (ROOT / 'build' / 'Release', ROOT / 'build', ROOT):
        if (directory / name).is_file():
            return directory / name
    raise FileNotFoundError('Build with CMake first, or pass --exe /path/to/email')


def launch(executable, config, directory, output, env=None):
    options = {'creationflags': subprocess.CREATE_NEW_PROCESS_GROUP} if os.name == 'nt' else {}
    return subprocess.Popen([str(executable), '--config', str(config), '--no-browser'], cwd=str(directory),
                            stdout=output, stderr=subprocess.STDOUT, env=env, **options)


def stop(process, wait=10, tolerate_undelivered=False):
    if process.poll() is None:
        try:
            process.send_signal(signal.CTRL_BREAK_EVENT if os.name == 'nt' else signal.SIGTERM)
            try:
                process.wait(timeout=wait)
            except subprocess.TimeoutExpired:
                if not tolerate_undelivered:
                    raise
                # Windows occasionally never delivers a console control event to
                # a child whose startup DNS lookup failed; only cleanup relies on
                # this fallback, the graceful shutdown check uses the strict path.
                print('NOTE: console control event not delivered to process %d; terminating' % process.pid)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def run(executable):
    state = MailState()
    with ImapServer(('127.0.0.1', 0), MockImap) as imap, tempfile.TemporaryDirectory(prefix='email-integration-') as temp:
        imap.state = state
        thread = threading.Thread(target=imap.serve_forever, daemon=True)
        thread.start()
        temp = Path(temp)
        http_port = unused_port()
        config = temp / '邮箱配置.ini'
        write_config(config, imap.server_address[1], http_port)
        log_path = temp / 'server.log'
        with log_path.open('wb') as output:
            process = launch(executable, config, temp, output)
            try:
                def loaded():
                    code, data = request(http_port)
                    return data if code == 200 and data.get('last_success') and len(data['messages']) == 1 else None
                data = until(loaded, 'initial IMAP refresh')
                assert data['messages'][0]['subject'] == '中文测试：欢迎使用本地邮箱', data
                assert data['messages'][0]['from'].startswith('示例发件人'), data
                assert data['messages'][0]['uid'] == '101'
                print('PASS: config from arbitrary working directory; special password; UTF-8 BOM; Chinese headers')

                status, message = request(http_port, '/api/message/101')
                assert status == 200, message
                assert message['sender'] == '', message
                assert '你好，这是纯文本正文。' in message['text'], message
                assert '这是网页正文' in message['html'], message
                assert len(message['attachments']) == 1, message
                attachment = message['attachments'][0]
                assert attachment['filename'] == 'example.txt' and attachment['part'] == '2', attachment
                assert attachment['content_type'] == 'application/octet-stream' and attachment['size'] > 0, attachment
                assert len(message['images']) == 3, message
                assert [item['content_id'] for item in message['images']] == ['preview@email.test', '', 'binary@email.test']
                assert message['images'][1]['location'] == 'images/logo.png'
                for image in message['images']:
                    assert image['data_url'].startswith('data:image/png;base64,')
                    assert base64.b64decode(image['data_url'].split(',', 1)[1], validate=True) == PNG_BYTES
                assert not state.seen
                with state.lock:
                    fetched = [section for uid, section in state.fetched_parts if uid == 101]
                assert '2' not in fetched, fetched
                assert {'1.1', '1.2.1', '1.2.2', '1.2.3', '1.2.4'} <= set(fetched), fetched
                print('PASS: BODYSTRUCTURE part fetch, CID/Content-Location images, Base64/quoted-printable/binary image bytes and BODY.PEEK')

                with OPENER.open('http://127.0.0.1:%d/api/attachment/101/2' % http_port, timeout=12) as response:
                    attachment_body = response.read()
                    disposition = response.headers.get('Content-Disposition', '')
                    assert response.status == 200 and attachment_body == b'not downloaded by the browser', attachment_body
                    assert 'filename="example.txt"' in disposition and "filename*=UTF-8''example.txt" in disposition, disposition
                    assert response.headers.get('Content-Type', '').startswith('application/octet-stream'), response.headers
                    assert response.headers.get('X-Content-Type-Options') == 'nosniff'
                assert request(http_port, '/api/attachment/101/1')[0] == 502
                print('PASS: attachment download by part with Content-Disposition and body-part restriction')

                status, html = request(http_port, '/')
                assert status == 200 and '本地邮箱' in html and 'iframe' in html
                assert TEST_PASSWORD not in html and TEST_PASSWORD not in json.dumps(data)
                assert request(http_port, '/config.ini')[0] == 404
                assert request(http_port, '/api/refresh', 'POST', {'Origin': 'https://evil.invalid'})[0] == 403
                connection = http.client.HTTPConnection('127.0.0.1', http_port)
                connection.request('GET', '/api/messages', headers={'Host': 'evil.invalid'})
                assert connection.getresponse().status == 403
                connection.close()
                print('PASS: HTTP page, no config download, password absent from API, Host and Origin checks')

                gbk = ('From: legacy@example.test\r\nTo: reader@example.test\r\nSubject: ' + Header('旧编码邮件', 'gb2312').encode() + '\r\nContent-Type: text/plain; charset=gbk\r\nContent-Transfer-Encoding: base64\r\n\r\n').encode('ascii') + base64.b64encode('这是 GBK 正文。'.encode('gbk')) + b'\r\n'
                with state.lock:
                    state.messages[202] = gbk
                until(lambda: request(http_port)[1]['total'] == 2, 'automatic interval refresh')
                status, message = request(http_port, '/api/message/202')
                assert status == 200 and message['subject'] == '旧编码邮件' and '这是 GBK 正文。' in message['text'], message
                print('PASS: automatic refresh and GB2312/GBK decoding')

                base_searches = state.searches
                until(lambda: request(http_port)[1] and state.searches >= base_searches + 10, 'many request-driven refreshes', timeout=20)
                # 4 HTTP worker threads plus the startup thread each log in at
                # most once, while every refresh issues a SEARCH command. Viewing
                # message 101 adds one reconnect: libcurl finishes a short literal
                # (BODY.PEEK[1.2.3]) before reading the trailing FETCH metadata,
                # leaving unread bytes on the socket so the connection is renewed.
                assert state.logins <= 6, state.logins
                print('PASS: IMAP easy handle reuses the authenticated connection across refreshes')

                with OPENER.open('http://127.0.0.1:%d/api/raw/101' % http_port, timeout=12) as response:
                    raw_download = response.read()
                    disposition = response.headers.get('Content-Disposition', '')
                    assert response.status == 200 and raw_download == state.messages[101], (response.status, len(raw_download))
                    assert response.headers.get('Content-Type', '').startswith('message/rfc822'), response.headers
                    assert response.headers.get('X-Content-Type-Options') == 'nosniff'
                    encoded_name = urllib.parse.quote('中文测试：欢迎使用本地邮箱.eml', safe='')
                    assert "filename*=UTF-8''" + encoded_name in disposition, disposition
                    assert 'filename="message-101.eml"' in disposition, disposition
                assert not state.seen
                assert request(http_port, '/api/raw/404')[0] == 502
                assert request(http_port, '/api/raw/101?mailbox=Missing')[0] == 502
                print('PASS: original message download returns raw .eml with subject filename and BODY.PEEK leaves it unread')

                with state.lock:
                    state.messages[102] = (b'From: unread@example.test\r\nTo: reader@example.test\r\n'
                                           b'Subject: read state probe\r\n\r\nbody\r\n')
                try:
                    until(lambda: any(m['uid'] == '102' for m in request(http_port)[1]['messages']),
                          'read-state probe fixture loaded')
                    initial = request(http_port)[1]
                    probe = next(m for m in initial['messages'] if m['uid'] == '102')
                    assert probe['seen'] is False, probe
                    assert not state.seen

                    def post_seen(uid, payload):
                        return request(http_port, '/api/message/%s/seen' % uid, 'POST',
                                       {'Content-Type': 'application/json'}, json.dumps(payload))

                    code, marked = post_seen(102, {'seen': True})
                    assert code == 200 and marked == {'ok': True, 'uid': '102', 'seen': True}, (code, marked)
                    assert 102 in state.seen and 'UID STORE 102 +FLAGS.SILENT (\\Seen)' in state.commands
                    code, listed = request(http_port)
                    assert code == 200 and next(m for m in listed['messages'] if m['uid'] == '102')['seen'] is True, listed
                    code, body = request(http_port, '/api/message/102')
                    assert code == 200 and 'body' in body['text'] and 102 in state.seen, body
                    assert request(http_port, '/api/raw/102')[0] == 200 and 102 in state.seen
                    print('PASS: mark message read via UID STORE +FLAGS updates server state and cache; reads keep the flag')

                    with OPENER.open('http://127.0.0.1:%d/api/attachment/101/2' % http_port, timeout=12) as response:
                        assert response.read() == b'not downloaded by the browser'
                    assert 101 not in state.seen
                    print('PASS: attachment download still uses BODY.PEEK and does not mark messages read')

                    code, found = request(http_port, '/api/messages?q=read')
                    assert code == 200 and any(m['uid'] == '102' and m['seen'] is True for m in found['messages']), found
                    code, unread = post_seen(102, {'seen': False})
                    assert code == 200 and unread == {'ok': True, 'uid': '102', 'seen': False}, (code, unread)
                    assert 102 not in state.seen and 'UID STORE 102 -FLAGS.SILENT (\\Seen)' in state.commands
                    code, found = request(http_port, '/api/messages?q=read')
                    assert code == 200 and any(m['uid'] == '102' and m['seen'] is False for m in found['messages']), found
                    code, listed = request(http_port)
                    assert code == 200 and next(m for m in listed['messages'] if m['uid'] == '102')['seen'] is False, listed
                    print('PASS: mark message unread via UID STORE -FLAGS updates list and cached search result immediately')

                    for bad_uid in ('0', '4294967296'):
                        code, error = post_seen(bad_uid, {'seen': True})
                        assert code == 400 and 'Invalid message UID' in error['error'], (code, error)
                    for payload in ({}, {'seen': 'true'}, {'seen': 1}, {'seen': None}):
                        code, error = post_seen(102, payload)
                        assert code == 400 and 'Invalid' in error['error'], (code, payload, error)
                    code, error = request(http_port, '/api/message/102/seen', 'POST', {'Content-Type': 'application/json'}, 'not-json')
                    assert code == 400, (code, error)
                    code, error = request(http_port, '/api/message/102/seen?section=imap.Missing', 'POST',
                                          {'Content-Type': 'application/json'}, json.dumps({'seen': True}))
                    assert code == 404 and 'Unknown account' in error['error'], (code, error)
                    assert 102 not in state.seen
                    print('PASS: read-state endpoint rejects invalid UID, payload and unknown account')

                    with state.lock:
                        state.fail_store = True
                    try:
                        code, error = post_seen(102, {'seen': True})
                        assert code == 502 and 'IMAP command rejected' in error['error'] and 'STORE rejected' in error['error'], (code, error)
                        assert 102 not in state.seen
                    finally:
                        with state.lock:
                            state.fail_store = False
                    print('PASS: rejected UID STORE surfaces server reason without changing cached state')
                finally:
                    with state.lock:
                        state.messages.pop(102, None)
                    until(lambda: not any(m['uid'] == '102' for m in request(http_port)[1]['messages']),
                          'read-state probe fixture removed')

                malformed = (b'From: malformed@example.test\r\nTo: reader@example.test\r\n'
                             b'Subject: malformed UTF-8 body\r\n'
                             b'Content-Type: text/plain; charset=utf-8\r\n'
                             b'Content-Transfer-Encoding: base64\r\n\r\n')
                malformed += base64.b64encode('你好，UTF-8 正文。'.encode('utf-8') + b'\xff' + '后半段中文仍应正常。'.encode('utf-8')) + b'\r\n'
                with state.lock:
                    state.messages[405] = malformed
                try:
                    status, message = request(http_port, '/api/message/405')
                    assert status == 200, message
                    assert '你好，UTF-8 正文。' in message['text'] and '后半段中文仍应正常。' in message['text'], message
                    assert '\ufffd' in message['text'], message
                finally:
                    with state.lock:
                        del state.messages[405]
                until(lambda: request(http_port)[1]['total'] == 2, 'malformed UTF-8 fixture removed')
                print('PASS: invalid UTF-8 byte does not garble the rest of a UTF-8 message')

                with state.lock:
                    state.messages[406] = rfc2231_message()
                try:
                    until(lambda: request(http_port)[1]['total'] == 3, 'RFC 2231 fixture loaded')
                    status, rfc = request(http_port, '/api/message/406')
                    assert status == 200 and '见附件。' in rfc['text'], rfc
                    names = {item['filename']: item for item in rfc['attachments']}
                    assert set(names) == {'中文报告.pdf', '长文件名分段.bin'}, names
                    with OPENER.open('http://127.0.0.1:%d/api/attachment/406/%s' % (http_port, names['中文报告.pdf']['part']), timeout=12) as response:
                        assert response.read() == b'%PDF-1.4\n' and response.status == 200
                        disposition = response.headers.get('Content-Disposition', '')
                        assert "filename*=UTF-8''%E4%B8%AD%E6%96%87%E6%8A%A5%E5%91%8A.pdf" in disposition, disposition
                        assert response.headers.get('Content-Type', '').startswith('application/pdf')
                    with OPENER.open('http://127.0.0.1:%d/api/attachment/406/%s' % (http_port, names['长文件名分段.bin']['part']), timeout=12) as response:
                        assert response.read() == b'ABCDEFG' and response.status == 200
                finally:
                    with state.lock:
                        state.messages.pop(406, None)
                until(lambda: request(http_port)[1]['total'] == 2, 'RFC 2231 fixture removed')
                print('PASS: RFC 2231 filename* and filename*0*/filename*1* attachments decode and download')

                with state.lock:
                    state.fetch_chunk_size = 97
                try:
                    status, message = request(http_port, '/api/message/101')
                    assert status == 200, message
                    assert all(base64.b64decode(image['data_url'].split(',', 1)[1]) == PNG_BYTES for image in message['images'])
                    assert request(http_port, '/api/message/202')[0] == 200
                finally:
                    with state.lock:
                        state.fetch_chunk_size = 0
                print('PASS: coalesced and fragmented FETCH responses, including UID after the literal')

                with state.lock:
                    state.fail_fetch_completion = True
                try:
                    assert request(http_port, '/api/message/202')[0] == 502
                finally:
                    with state.lock:
                        state.fail_fetch_completion = False
                assert request(http_port, '/api/message/202')[0] == 200
                print('PASS: failed FETCH completion is reported even after a complete literal')

                with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                    results = list(pool.map(lambda _: request(http_port, '/api/message/101'), range(4)))
                assert all(status == 200 for status, _ in results)
                print('PASS: concurrent libcurl requests complete independently')

                with state.lock:
                    state.messages[303] = b'From: a@example.test\r\nSubject: too big\r\n\r\n' + b'x' * (1024 * 1024 + 1)
                assert request(http_port, '/api/refresh', 'POST')[0] == 202
                until(lambda: request(http_port)[1]['total'] == 3, 'manual refresh')
                data = request(http_port)[1]
                assert [item['uid'] for item in data['messages']] == ['303', '202', '101'], data
                assert data['total'] == 3 and data['has_more'] is False, data
                assert request(http_port, '/api/message/303')[0] == 502
                assert request(http_port, '/api/message/999')[0] == 502
                status, error = request(http_port, '/api/raw/303')
                assert status == 502 and 'max_message_mb' in error['error'], (status, error)
                status, error = request(http_port, '/api/raw/999')
                assert status == 502 and 'no longer exists' in error['error'], (status, error)
                print('PASS: manual refresh, single-page list totals, oversized body and deleted-message errors')

                with state.lock:
                    state.messages[404] = b'From: a@example.test\r\nSubject: underreported size\r\n\r\n' + b'x' * (1024 * 1024 + 131072)
                    state.reported_sizes[404] = 128
                try:
                    status, error = request(http_port, '/api/message/404')
                    assert status == 502 and 'size limit' in error['error'], error
                    status, error = request(http_port, '/api/raw/404')
                    assert status == 502 and 'size limit' in error['error'], error
                finally:
                    with state.lock:
                        del state.messages[404]
                        del state.reported_sizes[404]
                print('PASS: streaming response limit also rejects underreported message sizes')

                # A pooled IMAP session stays authenticated, so simulate a dropped
                # connection to force a fresh LOGIN that the server rejects.
                with state.lock:
                    state.fail_login = True
                    state.force_disconnect = True
                request(http_port, '/api/refresh', 'POST')
                until(lambda: 'login failed' in request(http_port)[1]['error'], 'login error surfaced')
                assert [m['uid'] for m in request(http_port)[1]['messages']] == ['303', '202', '101']
                with state.lock:
                    state.fail_login = False
                    state.messages.clear()
                until(lambda: request(http_port)[1]['last_success'] and not request(http_port)[1]['error'] and request(http_port)[1]['total'] == 0, 'automatic recovery into empty inbox')
                assert not state.seen
                print('PASS: login failure, retained list on error, automatic recovery, empty inbox')

                with state.lock:
                    state.noop_drain_size = 150000
                    drain_body = (b'x' * 998 + b'\r\n') * 1000
                    state.messages[507] = (b'From: drain@example.test\r\nSubject: drain\r\n'
                                           b'Content-Type: text/plain; charset=utf-8\r\n\r\n' + drain_body)
                try:
                    status, message = request(http_port, '/api/message/507')
                    assert status == 200 and len(message['text']) == len(drain_body) \
                        and message['text'].encode('utf-8') == drain_body, message
                finally:
                    with state.lock:
                        state.noop_drain_size = 0
                        del state.messages[507]
                until(lambda: request(http_port)[1]['total'] == 0, 'drain fixture removed')
                print('PASS: NOOP drain metadata does not consume the FETCH response size budget')

                with state.lock:
                    state.messages[506] = b'From: race@example.test\r\nSubject: race\r\n\r\nbody\r\n'
                until(lambda: request(http_port)[1]['total'] == 1, 'SEARCH/FETCH race fixture loaded')
                with state.lock:
                    state.delete_after_search = True
                assert request(http_port, '/api/refresh', 'POST')[0] == 202
                until(lambda: request(http_port)[1]['total'] == 0 and not request(http_port)[1]['error'], 'empty inbox after SEARCH/FETCH race', timeout=10)
                print('PASS: messages removed between SEARCH and FETCH yield an empty inbox')
            finally:
                stop(process)
                if sys.exc_info()[0] is not None:
                    print(log_path.read_text(encoding='utf-8', errors='replace'))
                    imap.shutdown()
        log = log_path.read_text(encoding='utf-8', errors='replace')
        assert TEST_PASSWORD not in log
        assert 'Server: http://localhost:%d' % http_port in log
        assert 'Stopping server...' in log and process.returncode == 0, log
        print('PASS: console address, password redaction and graceful signal shutdown')

        write_config(config, imap.server_address[1], http_port, configured=False)
        with log_path.open('wb') as output:
            process = launch(executable, config, temp, output)
            try:
                data = until(lambda: request(http_port)[1], 'unconfigured page')
                assert data['configured'] is False
                assert request(http_port, '/')[0] == 200
                assert request(http_port, '/api/refresh', 'POST')[0] == 503
                assert request(http_port, '/api/message/101/seen', 'POST',
                               {'Content-Type': 'application/json'}, json.dumps({'seen': True}))[0] == 503
                status, manifest = request(http_port, '/api/i18n/manifest')
                assert status == 200 and isinstance(manifest, list) and manifest, (status, manifest)
                codes = [entry['code'] for entry in manifest]
                assert 'zh-CN' in codes and 'en' in codes, manifest
                for code in codes:
                    status, pack = request(http_port, '/api/i18n/' + code)
                    assert status == 200 and 'appTitle' in pack and 'inbox' in pack and 'languageAuto' in pack, (code, status, pack)
                assert request(http_port, '/api/i18n/unknown')[0] == 404
                assert request(http_port, '/api/i18n/zh-CN.json')[0] == 404
            finally:
                stop(process)
        print('PASS: missing credentials still serve the setup page; i18n manifest and packs served with whitelist validation')

        auto_config = temp / 'auto-generated.ini'
        assert not auto_config.exists()
        probe = socket.socket()
        try:
            probe.bind(('127.0.0.1', 8080))
            default_port_free = True
        except OSError:
            default_port_free = False
        finally:
            probe.close()
        with log_path.open('wb') as output:
            process = launch(executable, auto_config, temp, output)
            try:
                until(lambda: auto_config.is_file() and auto_config.stat().st_size > 0, 'default config generated')
                generated = auto_config.read_text(encoding='utf-8')
                template = (ROOT / 'config.ini').read_text(encoding='utf-8-sig')
                normalize = lambda text: text.replace('\r\n', '\n')
                assert normalize(generated) == normalize(template), 'generated config differs from config.ini template'
                assert generated.startswith('; Save this file as UTF-8') and 'email.exe' not in generated
                assert re.search(r'^\[http\]', generated, re.M) and generated.index('[http]') < generated.index('[imap]')
                if default_port_free:
                    data = until(lambda: request(8080)[1], 'default config setup page')
                    assert data['configured'] is False, data
                until(lambda: b'Created default config' in log_path.read_bytes(), 'generated config log')
            finally:
                stop(process)
        print('PASS: missing config.ini is generated with default values and serves the setup page')

        base_searches = state.searches
        state.search_delay = 2.0
        refresh_port = unused_port()
        refresh_config = temp / 'refresh-queue.ini'
        write_config(refresh_config, imap.server_address[1], refresh_port)
        refresh_config.write_text(refresh_config.read_text(encoding='utf-8-sig')
                                  .replace('refresh_interval = 1', 'refresh_interval = 60'), encoding='utf-8')
        with log_path.open('wb') as output:
            process = launch(executable, refresh_config, temp, output)
            try:
                until(lambda: state.searches >= base_searches + 1, 'startup refresh in progress')
                assert request(refresh_port, '/api/refresh', 'POST')[0] == 202
                until(lambda: state.searches >= base_searches + 2, 'manual refresh after in-flight refresh', timeout=12)
                assert request(refresh_port)[1].get('last_success')
            finally:
                stop(process)
                state.search_delay = 0.0
        print('PASS: manual refresh during an in-flight refresh still refreshes immediately after')

        driven_port = unused_port()
        driven_config = temp / 'driven-refresh.ini'
        write_config(driven_config, imap.server_address[1], driven_port)
        driven_config.write_text(driven_config.read_text(encoding='utf-8-sig')
                                 .replace('refresh_interval = 1', 'refresh_interval = 4'), encoding='utf-8')
        with log_path.open('wb') as output:
            process = launch(executable, driven_config, temp, output)
            try:
                until(lambda: request(driven_port)[1].get('last_success'), 'startup refresh')
                base_total = request(driven_port)[1]['total']
                base = state.searches
                for _ in range(4):
                    assert request(driven_port)[1]['total'] == base_total
                assert state.searches == base, (base, state.searches)
                print('PASS: startup refreshes once; requests below the minimum interval do not refresh')

                with state.lock:
                    state.messages[608] = b'From: driven@example.test\r\nSubject: driven\r\n\r\nbody\r\n'
                assert request(driven_port, '/api/refresh', 'POST')[0] == 202
                data = request(driven_port)[1]
                assert data['total'] == base_total + 1 and data['messages'][0]['uid'] == '608', data
                assert state.searches == base + 1, (base, state.searches)
                with state.lock:
                    del state.messages[608]
                print('PASS: manual refresh bypasses the minimum interval')

                until(lambda: request(driven_port)[1]['total'] == base_total and state.searches >= base + 2,
                      'request-driven refresh after the minimum interval', timeout=10)
                print('PASS: /api/messages refreshes once the minimum interval has elapsed')
            finally:
                stop(process)
                with state.lock:
                    state.messages.pop(608, None)

        with ProxyServer(('127.0.0.1', 0), ProxyHandler) as proxy:
            proxy.connections = []
            proxy.imap_port = imap.server_address[1]
            threading.Thread(target=proxy.serve_forever, daemon=True).start()
            try:
                proxy_http_port = unused_port()
                proxy_config = temp / 'proxy.ini'
                write_config(proxy_config, imap.server_address[1], proxy_http_port)
                proxy_config.write_text(proxy_config.read_text(encoding='utf-8-sig')
                    .replace('server = 127.0.0.1', 'server = imap.invalid')
                    .replace('proxy = ', 'proxy = http://127.0.0.1:%d' % proxy.server_address[1]), encoding='utf-8')
                with log_path.open('wb') as output:
                    process = launch(executable, proxy_config, temp, output)
                    try:
                        until(lambda: request(proxy_http_port)[1].get('last_success'), 'IMAP via configured proxy')
                        assert proxy.connections, proxy.connections
                    finally:
                        stop(process)
                print('PASS: [imap] proxy routes IMAP through the configured proxy')

                before = len(proxy.connections)
                env = dict(os.environ)
                for key in ('http_proxy', 'HTTP_PROXY', 'all_proxy', 'ALL_PROXY', 'https_proxy', 'HTTPS_PROXY'):
                    env[key] = 'http://127.0.0.1:%d' % proxy.server_address[1]
                env['no_proxy'] = env['NO_PROXY'] = 'localhost,127.0.0.1'
                write_config(proxy_config, imap.server_address[1], proxy_http_port)
                with log_path.open('wb') as output:
                    process = launch(executable, proxy_config, temp, output, env=env)
                    try:
                        until(lambda: request(proxy_http_port)[1].get('last_success'), 'direct local IMAP with proxy environment')
                        assert len(proxy.connections) == before, proxy.connections
                    finally:
                        stop(process)
                print('PASS: environment proxy is honored while loopback addresses bypass it')

                proxy_config.write_text(proxy_config.read_text(encoding='utf-8-sig')
                    .replace('server = 127.0.0.1', 'server = imap.invalid')
                    .replace('proxy = ', 'proxy = none'), encoding='utf-8')
                with log_path.open('wb') as output:
                    process = launch(executable, proxy_config, temp, output, env=env)
                    try:
                        # A DNS resolver or captive network may resolve imap.invalid,
                        # so accept any direct-connection failure as long as the
                        # environment proxy was bypassed and the mock was not reached.
                        def direct_failure():
                            code, data = request(proxy_http_port)
                            return data if code == 200 and data.get('error') and not data.get('last_success') else None
                        failed = until(direct_failure, 'proxy none overrides environment')
                        assert len(proxy.connections) == before, proxy.connections
                        assert 'Cannot resolve IMAP server' in failed['error'] or 'IMAP request failed' in failed['error'] \
                            or 'Cannot connect' in failed['error'] or 'timed out' in failed['error'], failed
                    finally:
                        # The unresolvable host makes console signal delivery unreliable on Windows.
                        stop(process, wait=4, tolerate_undelivered=True)
                print('PASS: proxy = none disables environment proxy')
            finally:
                if sys.exc_info()[0] is not None:
                    print(log_path.read_text(encoding='utf-8', errors='replace'))
                proxy.shutdown()
                proxy.server_close()

        with state.lock:
            state.messages[101] = sample_message()
            state.folder_messages['Work/Projects'] = {
                901: b'From: boss@example.test\r\nSender: assistant@example.test\r\nSubject: project plan\r\n\r\nhello\r\n'
            }
            state.folder_messages['Work/Projects/2026'] = {
                902: b'From: boss@example.test\r\nSubject: 2026 roadmap\r\n\r\nnext year\r\n'
            }
        multi_port = unused_port()
        multi_config = temp / 'multi.ini'
        multi_config.write_text(
            account_section('imap', imap.server_address[1]) + '\n' +
            account_section('imap.Work', imap.server_address[1], load_remote_images='true') + '\n' +
            http_section(multi_port), encoding='utf-8-sig')
        with log_path.open('wb') as output:
            process = launch(executable, multi_config, temp, output)
            try:
                def named_ready():
                    code, data = request(multi_port, '/api/messages?section=imap.Work')
                    return data if code == 200 and data.get('last_success') else None
                data = until(named_ready, 'named account refresh')
                assert [a['section'] for a in data['accounts']] == ['imap', 'imap.Work'], data['accounts']
                assert data['accounts'][0]['name'] == '' and data['accounts'][1]['name'] == 'Work', data['accounts']
                assert data['accounts'][0]['load_remote_images'] is False, data['accounts']
                assert data['accounts'][1]['load_remote_images'] is True, data['accounts']
                assert all('password' not in a for a in data['accounts'])
                assert data['section'] == 'imap.Work' and 'configured' in data
                code, default_data = request(multi_port, '/api/messages')
                assert code == 200 and default_data['section'] == 'imap', default_data
                code, message = request(multi_port, '/api/message/101?section=imap.Work')
                assert code == 200 and '你好，这是纯文本正文。' in message['text'], message
                assert message['load_remote_images'] is True, message
                code, default_message = request(multi_port, '/api/message/101')
                assert code == 200 and default_message['load_remote_images'] is False, default_message
                assert request(multi_port, '/api/messages?section=imap.Missing')[0] == 404
                assert request(multi_port, '/api/refresh?section=imap.Work', method='POST')[0] == 202
                code, folders = request(multi_port, '/api/folders?section=imap.Work')
                assert code == 200 and folders['delimiter'] == '/' and len(folders['folders']) == 9, folders
                listed = {f['name']: f['attributes'] for f in folders['folders']}
                assert {'INBOX', 'Sent', 'Work/Projects', 'Work/Projects/2026', '&XfJSIJZkkK5O9g-'} <= set(listed), folders
                assert '\\trash' in listed['Trash'] and '\\junk' in listed['Junk'] and '\\noselect' in listed['Work'], listed
                code, work = request(multi_port, '/api/messages?section=imap.Work&mailbox=Work%2FProjects')
                assert code == 200 and work['mailbox'] == 'Work/Projects', work
                assert [m['uid'] for m in work['messages']] == ['901'], work
                code, body = request(multi_port, '/api/message/901?section=imap.Work&mailbox=Work%2FProjects')
                assert code == 200 and body['subject'] == 'project plan' and body['sender'] == 'assistant@example.test', body
                code, marked = request(multi_port, '/api/message/901/seen?section=imap.Work&mailbox=Work%2FProjects',
                                       'POST', {'Content-Type': 'application/json'}, json.dumps({'seen': True}))
                assert code == 200 and marked == {'ok': True, 'uid': '901', 'seen': True}, (code, marked)
                assert 901 in state.seen
                code, marked = request(multi_port, '/api/message/901/seen?section=imap.Work&mailbox=Work%2FProjects',
                                       'POST', {'Content-Type': 'application/json'}, json.dumps({'seen': False}))
                assert code == 200 and marked == {'ok': True, 'uid': '901', 'seen': False} and 901 not in state.seen, (code, marked)
                assert request(multi_port, '/api/message/101/seen?section=imap.Missing', 'POST',
                               {'Content-Type': 'application/json'}, json.dumps({'seen': True}))[0] == 404
                code, nested = request(multi_port, '/api/messages?section=imap.Work&mailbox=Work%2FProjects%2F2026')
                assert code == 200 and nested['mailbox'] == 'Work/Projects/2026', nested
                assert [m['uid'] for m in nested['messages']] == ['902'], nested
                code, nested_body = request(multi_port, '/api/message/902?section=imap.Work&mailbox=Work%2FProjects%2F2026')
                assert code == 200 and nested_body['subject'] == '2026 roadmap', nested_body
                with OPENER.open('http://127.0.0.1:%d/api/raw/902?section=imap.Work&mailbox=Work%%2FProjects%%2F2026' % multi_port, timeout=12) as response:
                    work_raw = response.read()
                    disposition = response.headers.get('Content-Disposition', '')
                    assert response.status == 200 and work_raw == state.folder_messages['Work/Projects/2026'][902]
                    assert 'filename="2026 roadmap.eml"' in disposition, disposition
                    assert "filename*=UTF-8''2026%20roadmap.eml" in disposition, disposition
                assert [a['section'] for a in work['accounts']] == ['imap', 'imap.Work']
                code, found = request(multi_port, '/api/messages?section=imap.Work&mailbox=Work%2FProjects&q=project')
                assert code == 200 and found['query'] == 'project', found
                assert [m['uid'] for m in found['messages']] == ['901'], found
                code, missing = request(multi_port, '/api/messages?section=imap.Work&mailbox=Work%2FProjects&q=missing')
                assert code == 200 and missing['messages'] == [] and missing['total'] == 0, missing
                code, chinese = request(multi_port, '/api/messages?q=' + urllib.parse.quote('纯文本正文'))
                assert code == 200 and [m['uid'] for m in chinese['messages']] == ['101'], chinese
                assert any('CHARSET UTF-8' in cmd and 'TEXT' in cmd for cmd in state.commands)
            finally:
                stop(process)
        print('PASS: multiple named [imap.*] accounts with per-section API and default [imap] compatibility')
        print('PASS: IMAP LIST folders and per-mailbox list/message isolation')
        print('PASS: server-side UID SEARCH across subject, sender and body')

        # Startup config validation: a complete current-schema file is left
        # untouched, while missing, invalid, duplicate, unknown or obsolete
        # entries fall back to defaults and the file is rewritten in the latest
        # template format. The repaired values are used even if rewriting fails.
        valid_port = unused_port()
        valid_config = temp / 'valid.ini'
        write_config(valid_config, imap.server_address[1], valid_port)
        original_valid = valid_config.read_text(encoding='utf-8-sig') + '\n; keep this custom comment\n'
        valid_config.write_text(original_valid, encoding='utf-8')
        valid_log = temp / 'valid.log'
        with valid_log.open('wb') as output:
            process = launch(executable, valid_config, temp, output)
            try:
                until(lambda: request(valid_port)[1].get('last_success'), 'valid config startup')
            finally:
                stop(process)
        assert valid_config.read_text(encoding='utf-8') == original_valid
        valid_output = valid_log.read_text(encoding='utf-8', errors='replace')
        assert 'Config normalized and rewritten' not in valid_output, valid_output
        print('PASS: complete valid config.ini is not rewritten at startup')

        repair_port = unused_port()
        repair_config = temp / 'repair.ini'
        broken_text = (
            'stray = 1\n'
            '[]\n'
            'server = ignored@example.test\n'
            '[imap]\n'
            'server = 127.0.0.1\n'
            'port = %d\n'
            'username = reader@example.test\n'
            'password = %s\n'
            'security = none\n'
            'proxy = \n'
            'mailbox = \n'
            'refresh_interval = 0\n'
            'max_messages = 7\n'
            'max_attachment_mb = 0\n'
            'timeout = never\n'
            'high_fidelity = true\n'
            'load_remote_images = maybe\n'
            'mystery = 1\n'
            'port = 1\n'
            'this line has no equals sign\n'
            '= missing key\n'
            '[bogus]\n'
            'server = 10.0.0.1\n'
            '[http]\n'
            'port = %d\n'
            'allow_remote = true\n'
            'access_password = \n'
            'bind = not-an-ip\n'
            'open_browser = false\n'
        ) % (imap.server_address[1], TEST_PASSWORD, repair_port)
        repair_config.write_text(broken_text, encoding='utf-8-sig')
        repair_log = temp / 'repair.log'
        with repair_log.open('wb') as output:
            process = launch(executable, repair_config, temp, output)
            try:
                def repair_ready():
                    code, data = request(repair_port)
                    return data if code == 200 and data.get('last_success') else None
                repaired = until(repair_ready, 'startup with broken config repaired and server running')
                assert repaired['total'] == 1 and repaired['messages'][0]['uid'] == '101', repaired
                assert 'max_messages' not in repaired, repaired
            finally:
                stop(process)
        rewritten = repair_config.read_text(encoding='utf-8')
        assert not rewritten.startswith('\ufeff') and rewritten.startswith('; Save this file as UTF-8')
        for expected in ('[http]', '[imap]', 'port = %d' % repair_port, 'port = %d' % imap.server_address[1],
                         'allow_remote = false', 'bind = 0.0.0.0', 'open_browser = false',
                         'security = none', 'mailbox = INBOX', 'refresh_interval = 30',
                         'max_message_mb = 20', 'max_attachment_mb = 50', 'timeout = 30',
                         'load_remote_images = false', 'high_fidelity = true', 'idle = false'):
            assert expected in rewritten, (expected, rewritten)
        for dropped in ('max_messages', 'mystery', '\nport = 1\n', 'this line has no equals sign',
                        '[bogus]', '[]', 'stray', 'not-an-ip', '= missing key'):
            assert dropped not in rewritten, (dropped, rewritten)
        assert rewritten.count('[imap]') == 1 and rewritten.count('[http]') == 1, rewritten
        repair_output = repair_log.read_text(encoding='utf-8', errors='replace')
        for warning in ('duplicate key imap.port skipped', 'unused or obsolete key max_messages removed',
                        'refresh_interval is invalid; using default 30',
                        'allow_remote = true requires http.access_password; using allow_remote = false',
                        'Config normalized and rewritten'):
            assert warning in repair_output, (warning, repair_output)
        assert TEST_PASSWORD not in repair_output, repair_output
        print('PASS: invalid, missing, duplicate, unknown and obsolete config entries fall back to defaults and are rewritten')

        fallback_port = unused_port()
        fallback_config = temp / 'fallback.ini'
        write_config(fallback_config, imap.server_address[1], fallback_port)
        fallback_text = fallback_config.read_text(encoding='utf-8-sig').replace('max_attachment_mb = 50\n', '')
        fallback_config.write_text(fallback_text, encoding='utf-8-sig')
        blocking = temp / 'fallback.ini.tmp'
        blocking.mkdir()
        fallback_log = temp / 'fallback.log'
        try:
            with fallback_log.open('wb') as output:
                process = launch(executable, fallback_config, temp, output)
                try:
                    until(lambda: request(fallback_port)[1].get('last_success'), 'startup after failed config rewrite')
                    code, fallback_settings = request(fallback_port, '/api/settings')
                    assert code == 200 and fallback_settings['accounts'][0]['max_attachment_mb'] == 50, fallback_settings
                finally:
                    stop(process)
        finally:
            blocking.rmdir()
        assert fallback_config.read_text(encoding='utf-8-sig') == fallback_text
        fallback_output = fallback_log.read_text(encoding='utf-8', errors='replace')
        assert 'Cannot rewrite normalized config' in fallback_output and 'continuing with repaired in-memory settings' in fallback_output, fallback_output
        print('PASS: failed config rewrite still starts with the repaired in-memory settings')

        # IMAP IDLE: only `idle = true` accounts start the watcher, and only when the
        # server advertises IDLE. A pushed EXISTS refreshes despite a long interval.
        state.idle_supported = True
        with state.lock:
            state.messages = {101: sample_message()}
            state.idle_events.clear()
        idle_port = unused_port()
        idle_config = temp / 'idle.ini'
        write_config(idle_config, imap.server_address[1], idle_port)
        idle_config.write_text(idle_config.read_text(encoding='utf-8-sig')
            .replace('refresh_interval = 1', 'refresh_interval = 3600')
            .replace('idle = false', 'idle = true'), encoding='utf-8')
        with state.lock:
            idle_base = len(state.commands)
        with log_path.open('wb') as output:
            process = launch(executable, idle_config, temp, output)
            try:
                def idle_ready():
                    code, data = request(idle_port)
                    return data if code == 200 and data.get('last_success') and data.get('total') == 1 else None
                idle_ready_data = until(idle_ready, 'initial refresh with IDLE enabled')
                until(lambda: any(command.strip().upper() == 'IDLE' for command in state.commands[idle_base:]), 'IDLE command issued')
                until(lambda: b'IMAP IDLE listening' in log_path.read_bytes(), 'IDLE listening log')
                # With refresh_interval = 3600 the cache is returned without touching the mailbox.
                time.sleep(1.2)
                code, cached = request(idle_port)
                assert code == 200 and cached['total'] == 1 and cached['last_success'] == idle_ready_data['last_success'], cached
                idles = [command.strip().upper() for command in state.commands[idle_base:]]
                assert sum(1 for command in idles if command.startswith('UID SEARCH')) == 1, idles
                pushed_message = (b'From: push@example.test\r\nTo: reader@example.test\r\nSubject: pushed mail\r\n'
                                  b'Date: Fri, 11 Dec 2026 12:00:00 +0800\r\nContent-Type: text/plain; charset=utf-8\r\n'
                                  b'Content-Transfer-Encoding: 8bit\r\n\r\nnew mail via IDLE\r\n')
                with state.lock:
                    state.messages[102] = pushed_message
                    state.idle_events.setdefault('INBOX', []).append('* 2 EXISTS\r\n* 1 RECENT\r\n')
                def pushed():
                    code, data = request(idle_port)
                    return data if code == 200 and data.get('total') == 2 else None
                data = until(pushed, 'IDLE push refreshes the mailbox', timeout=8)
                assert [m['uid'] for m in data['messages']] == ['102', '101'], data['messages']
                assert data['messages'][0]['subject'] == 'pushed mail', data['messages']
            finally:
                stop(process)
        with state.lock:
            state.messages.pop(102, None)
        state.idle_supported = False
        print('PASS: IMAP IDLE push triggers immediate refresh despite the long refresh interval')

        # Without IDLE in CAPABILITY the watcher backs off and normal polling still works.
        with state.lock:
            fallback_base = len(state.commands)
        with log_path.open('wb') as output:
            process = launch(executable, idle_config, temp, output)
            try:
                until(lambda: request(idle_port)[1].get('last_success'), 'fallback refresh without IDLE')
                until(lambda: b'does not advertise IDLE' in log_path.read_bytes(), 'IDLE unsupported log')
                assert not any(command.strip().upper() == 'IDLE' for command in state.commands[fallback_base:])
            finally:
                stop(process)
        print('PASS: idle = true falls back to request-driven refresh when IDLE is not advertised')

        # Optional remote access: allow_remote requires access_password and gates the API behind a session.
        # Editing the file so allow_remote = true has no password is repaired at startup.
        write_config(config, imap.server_address[1], http_port)
        base_text = config.read_text(encoding='utf-8-sig')
        remote_missing = temp / 'remote_missing.ini'
        remote_missing.write_text(base_text.replace('allow_remote = false', 'allow_remote = true'), encoding='utf-8-sig')
        remote_missing_log = temp / 'remote_missing.log'
        with remote_missing_log.open('wb') as output:
            process = launch(executable, remote_missing, temp, output)
            try:
                code, data = until(lambda: (lambda r: r if r[0] == 200 and r[1].get('last_success') else None)(
                    request(http_port)), 'allow_remote without password downgraded at startup')
                assert data['configured'] is True, data
            finally:
                stop(process)
        repaired_remote = remote_missing.read_text(encoding='utf-8')
        assert '\nallow_remote = false\n' in repaired_remote and '\nallow_remote = true\n' not in repaired_remote, repaired_remote
        missing_output = remote_missing_log.read_text(encoding='utf-8', errors='replace')
        assert 'allow_remote = true requires http.access_password' in missing_output, missing_output
        print('PASS: allow_remote = true without access_password is downgraded to false and rewritten at startup')

        remote_port = unused_port()
        remote_config = temp / 'remote.ini'
        write_config(remote_config, imap.server_address[1], remote_port)
        remote_config.write_text(remote_config.read_text(encoding='utf-8-sig')
            .replace('allow_remote = false', 'allow_remote = true')
            .replace('access_password = ', 'access_password = remote-secret')
            .replace('bind = 0.0.0.0', 'bind = 127.0.0.1'), encoding='utf-8')
        remote_origin = 'http://127.0.0.1:%d' % remote_port
        def remote_request(path, method='GET', body=None, headers=None):
            req = urllib.request.Request('http://127.0.0.1:%d%s' % (remote_port, path), data=body, method=method, headers=headers or {})
            try:
                response = OPENER.open(req, timeout=12)
                return response.status, response.read(), response.headers
            except urllib.error.HTTPError as error:
                return error.code, error.read(), error.headers
        with log_path.open('wb') as output:
            process = launch(executable, remote_config, temp, output)
            try:
                def remote_ready():
                    code, session = request(remote_port, '/api/session')
                    return (code, session) if code == 200 else None
                code, session = until(remote_ready, 'remote access server ready')
                assert code == 200 and session == {'auth_required': True, 'authenticated': False}, session
                code, page_html = request(remote_port, '/')
                assert code == 200 and 'loginGate' in page_html and 'remote-secret' not in page_html
                assert request(remote_port, '/api/messages')[0] == 401
                assert request(remote_port, '/api/notifications')[0] == 401
                assert request(remote_port, '/api/attachment/101/2')[0] == 401
                assert request(remote_port, '/api/refresh', 'POST')[0] == 401
                assert request(remote_port, '/api/message/101/seen', 'POST',
                               {'Content-Type': 'application/json'}, json.dumps({'seen': True}))[0] == 401
                assert request(remote_port, '/api/i18n/zh-CN')[0] == 200
                login_json = json.dumps({'password': 'remote-secret'}).encode()
                code, body, headers = remote_request('/api/login', 'POST', json.dumps({'password': 'wrong'}).encode(), {'Content-Type': 'application/json', 'Origin': remote_origin})
                assert code == 401 and 'Set-Cookie' not in headers, (code, body)
                code, body, headers = remote_request('/api/login', 'POST', login_json, {'Content-Type': 'application/json', 'Origin': 'http://evil.invalid'})
                assert code == 403, (code, body)
                code, body, headers = remote_request('/api/login', 'POST', login_json, {'Content-Type': 'application/json', 'Origin': remote_origin})
                assert code == 200, (code, body)
                set_cookie = headers.get('Set-Cookie', '')
                assert set_cookie.startswith('mail_session=') and 'HttpOnly' in set_cookie and 'SameSite=Strict' in set_cookie, set_cookie
                cookie = set_cookie.split(';', 1)[0]
                auth = {'Cookie': cookie}
                until(lambda: request(remote_port, '/api/messages', headers=auth)[1].get('last_success'), 'authenticated refresh')
                code, notices = request(remote_port, '/api/notifications', headers=auth)
                assert code == 200 and len(notices['accounts']) == 1, notices
                assert notices['accounts'][0]['section'] == 'imap' and notices['accounts'][0]['messages'][0]['uid'] == '101', notices
                code, session = request(remote_port, '/api/session', headers=auth)
                assert session == {'auth_required': True, 'authenticated': True}, session
                code, attachment, _ = remote_request('/api/attachment/101/2', headers=auth)
                assert code == 200 and attachment == b'not downloaded by the browser', (code, attachment)
                for flag in (True, False):
                    code, marked, _ = remote_request('/api/message/101/seen', 'POST',
                                                     json.dumps({'seen': flag}).encode(),
                                                     {'Content-Type': 'application/json', 'Origin': remote_origin, 'Cookie': cookie})
                    assert code == 200 and json.loads(marked) == {'ok': True, 'uid': '101', 'seen': flag}, (code, marked)
                assert 101 not in state.seen
                connection = http.client.HTTPConnection('127.0.0.1', remote_port)
                connection.request('GET', '/api/messages', headers={'Host': 'evil.invalid', 'Cookie': cookie})
                assert connection.getresponse().status == 403
                connection.close()
                code, _, _ = remote_request('/api/refresh', 'POST', b'', {'Cookie': cookie, 'Origin': 'http://evil.invalid'})
                assert code == 403
                code, _, _ = remote_request('/api/refresh', 'POST', b'', {'Cookie': cookie, 'Origin': remote_origin})
                assert code == 202
                code, _, _ = remote_request('/api/logout', 'POST', b'', {'Cookie': cookie, 'Origin': remote_origin})
                assert code == 200
                assert request(remote_port, '/api/messages', headers=auth)[0] == 401
                assert request(remote_port, '/api/notifications', headers=auth)[0] == 401
                for _ in range(5):
                    code, _, _ = remote_request('/api/login', 'POST', json.dumps({'password': 'wrong'}).encode(), {'Content-Type': 'application/json', 'Origin': remote_origin})
                    assert code == 401, code
                code, _, _ = remote_request('/api/login', 'POST', login_json, {'Content-Type': 'application/json', 'Origin': remote_origin})
                assert code == 429, code
            finally:
                stop(process)
        print('PASS: remote access requires a password session cookie, rejects bad Host/Origin and throttles repeated failures')

        # Saving settings in the UI writes config.ini and hot-applies accounts, limits and listener settings.
        def settings_payload(settings_obj):
            http = settings_obj['http']
            payload_http = {
                'port': str(http['port']),
                'allow_remote': 'true' if http['allow_remote'] else 'false',
                'bind': http['bind'],
                'open_browser': 'true' if http['open_browser'] else 'false',
            }
            accounts = []
            for acc in settings_obj['accounts']:
                accounts.append({
                    'section': acc['section'], 'server': acc['server'], 'port': str(acc['port']),
                    'account': acc['account'], 'security': acc['security'], 'proxy': acc['proxy'],
                    'mailbox': acc['mailbox'], 'refresh_interval': str(acc['refresh_interval']),
                    'max_message_mb': str(acc['max_message_mb']),
                    'max_attachment_mb': str(acc['max_attachment_mb']), 'timeout': str(acc['timeout']),
                    'load_remote_images': 'true' if acc['load_remote_images'] else 'false',
                    'high_fidelity': 'true' if acc['high_fidelity'] else 'false',
                    'idle': 'true' if acc['idle'] else 'false',
                })
            return {'http': payload_http, 'accounts': accounts}

        with state.lock:
            state.messages = {
                101: sample_message(),
                910: b'From: two@example.test\r\nSubject: second mail\r\n\r\ntwo\r\n',
            }
        settings_port = unused_port()
        settings_config = temp / 'settings.ini'
        write_config(settings_config, imap.server_address[1], settings_port)
        settings_config.write_text(settings_config.read_text(encoding='utf-8-sig') + '\n; keep this comment\n', encoding='utf-8')
        with log_path.open('wb') as output:
            process = launch(executable, settings_config, temp, output)
            try:
                def settings_get():
                    code, data = request(settings_port, '/api/settings')
                    return data if code == 200 else None
                settings_obj = until(settings_get, 'settings endpoint')
                assert settings_obj['http'] == {'port': settings_port, 'allow_remote': False,
                    'access_password_set': False, 'bind': '0.0.0.0', 'open_browser': False}, settings_obj['http']
                assert [a['section'] for a in settings_obj['accounts']] == ['imap']
                account = settings_obj['accounts'][0]
                assert account['password_set'] is True and 'password' not in account, account
                assert 'max_messages' not in account and account['load_remote_images'] is False, account
                assert 'max_messages' not in settings_obj['http'], settings_obj['http']
                until(lambda: request(settings_port)[1].get('total') == 2, 'settings fixture loaded')

                payload = settings_payload(settings_obj)
                payload['accounts'][0]['refresh_interval'] = '2'
                payload['accounts'][0]['load_remote_images'] = 'true'
                payload['accounts'].append({
                    'section': 'imap.Work', 'server': '127.0.0.1', 'port': str(imap.server_address[1]),
                    'account': 'reader@example.test', 'password': TEST_PASSWORD, 'security': 'none',
                    'proxy': '', 'mailbox': 'INBOX', 'refresh_interval': '1',
                    'max_message_mb': '1', 'max_attachment_mb': '50', 'timeout': '5',
                    'load_remote_images': 'false', 'high_fidelity': 'false', 'idle': 'false'
                })
                code, saved = request(settings_port, '/api/settings', 'POST',
                                      {'Content-Type': 'application/json'}, json.dumps(payload))
                assert code == 200 and saved['ok'] is True and saved['listen_changed'] is False, saved
                saved_text = settings_config.read_text(encoding='utf-8-sig')
                assert '; keep this comment' in saved_text, saved_text
                assert 'password = %s' % TEST_PASSWORD in saved_text, saved_text
                assert 'refresh_interval = 2' in saved_text and 'load_remote_images = true' in saved_text, saved_text
                assert 'max_messages' not in saved_text, saved_text
                assert '[imap.Work]' in saved_text, saved_text
                code, after = request(settings_port)
                assert code == 200 and 'max_messages' not in after and len(after['messages']) == 2 and after['total'] == 2, after
                assert [a['section'] for a in after['accounts']] == ['imap', 'imap.Work'], after['accounts']
                assert all('max_messages' not in a for a in after['accounts']), after['accounts']
                saved_settings = request(settings_port, '/api/settings')[1]
                assert saved_settings['accounts'][0]['refresh_interval'] == 2, saved_settings['accounts'][0]
                code, message = request(settings_port, '/api/message/101')
                assert code == 200 and message['load_remote_images'] is True, message
                def work_ready():
                    code, data = request(settings_port, '/api/messages?section=imap.Work')
                    return data if code == 200 and data.get('last_success') and data.get('total') == 2 else None
                work = until(work_ready, 'hot-added account refresh')
                assert work['section'] == 'imap.Work' and len(work['messages']) == 2, work
                assert process.poll() is None
                print('PASS: saving settings rewrites config.ini, preserves comments/passwords and hot-applies options and new accounts')

                bad_payload = settings_payload(until(settings_get, 'settings after save'))
                bad_payload['accounts'][0]['refresh_interval'] = '0'
                code, bad = request(settings_port, '/api/settings', 'POST',
                                    {'Content-Type': 'application/json'}, json.dumps(bad_payload))
                assert code == 400 and 'refresh_interval' in bad['error'], bad
                assert 'refresh_interval = 2' in settings_config.read_text(encoding='utf-8-sig')
                bad_payload = settings_payload(until(settings_get, 'settings after save'))
                bad_payload['http']['allow_remote'] = 'true'
                bad_payload['http']['bind'] = '127.0.0.1'
                code, bad = request(settings_port, '/api/settings', 'POST',
                                    {'Content-Type': 'application/json'}, json.dumps(bad_payload))
                assert code == 400 and 'access_password' in bad['error'], bad
                assert 'allow_remote = false' in settings_config.read_text(encoding='utf-8-sig')
                assert request(settings_port, '/api/messages?section=imap.Work')[0] == 200
                print('PASS: invalid settings are rejected without changing config.ini or the running accounts')

                rebound_port = unused_port()
                rebound_payload = settings_payload(until(settings_get, 'settings before rebound'))
                rebound_payload['http']['port'] = str(rebound_port)
                code, rebound = request(settings_port, '/api/settings', 'POST',
                                        {'Content-Type': 'application/json'}, json.dumps(rebound_payload))
                assert code == 200 and rebound['ok'] and rebound['listen_changed'] is True and rebound['port'] == rebound_port, rebound
                def rebound_ready():
                    code, data = request(rebound_port, '/api/settings')
                    return data if code == 200 else None
                rebound_settings = until(rebound_ready, 'HTTP listener rebound to the new port', timeout=15)
                assert rebound_settings['http']['port'] == rebound_port
                assert [a['section'] for a in rebound_settings['accounts']] == ['imap', 'imap.Work']
                assert 'port = %d' % rebound_port in settings_config.read_text(encoding='utf-8-sig')
                with socket.socket() as probe:
                    assert probe.connect_ex(('127.0.0.1', settings_port)) != 0, 'old port should be closed after rebinding'
                code, work_after = request(rebound_port, '/api/messages?section=imap.Work')
                assert code == 200 and work_after['configured'] is True, work_after
                assert process.poll() is None
                print('PASS: changing the web port writes config.ini and rebinds the server immediately')
            finally:
                stop(process)
        with state.lock:
            state.messages.pop(910, None)

        # Pagination: 50 messages per page, before_uid cursors older pages, and
        # headers are fetched lazily per page instead of for the whole mailbox.
        with state.lock:
            state.seen.clear()
            state.seen.update({320, 300})
            state.messages = {}
            for uid in range(201, 321):
                state.messages[uid] = (
                    b'From: Bulk Sender <bulk@example.test>\r\nTo: reader@example.test\r\n'
                    b'Subject: batch %d\r\nDate: Fri, 11 Dec 2026 10:00:00 +0800\r\n'
                    b'Content-Type: text/plain; charset=utf-8\r\n\r\nbulk body %d\r\n' % (uid, uid))
        paging_port = unused_port()
        paging_config = temp / 'paging.ini'
        write_config(paging_config, imap.server_address[1], paging_port)
        paging_log = temp / 'paging.log'
        with state.lock:
            cmd_base = len(state.commands)
        with paging_log.open('wb') as output:
            process = launch(executable, paging_config, temp, output)
            try:
                def paging_ready():
                    code, data = request(paging_port)
                    return data if code == 200 and data.get('last_success') and data.get('total') == 120 else None
                first = until(paging_ready, 'paged inbox initial refresh')
                assert len(first['messages']) == 50 and first['has_more'] is True and first['total'] == 120, first
                assert 'max_messages' not in first, first
                assert [m['uid'] for m in first['messages']] == [str(uid) for uid in range(320, 270, -1)], first
                assert first['messages'][0]['seen'] is True and first['messages'][1]['seen'] is False, first['messages'][:2]
                assert first['messages'][19]['seen'] is False and first['messages'][21]['seen'] is False
                assert first['messages'][20]['uid'] == '300' and first['messages'][20]['seen'] is True, first['messages'][20]
                assert first['accounts'][0]['section'] == 'imap'

                def header_batches(since):
                    with state.lock:
                        commands = list(state.commands[since:])
                    batches = []
                    for command in commands:
                        if command.startswith('UID FETCH') and 'HEADER.FIELDS' in command:
                            batches.append([int(uid) for uid in command.split(' ', 3)[2].split(',')])
                    return batches

                startup_batches = header_batches(cmd_base)
                assert any(batch == list(range(320, 270, -1)) for batch in startup_batches), startup_batches
                assert all(len(batch) <= 50 for batch in startup_batches), startup_batches

                cursor = first['messages'][-1]['uid']
                code, second = request(paging_port, '/api/messages?before_uid=' + cursor)
                assert code == 200 and second['has_more'] is True and second['total'] == 120, second
                assert [m['uid'] for m in second['messages']] == [str(uid) for uid in range(270, 220, -1)], second
                assert all(m['seen'] is False for m in second['messages'])
                batches = header_batches(cmd_base)
                assert batches[-1] == list(range(270, 220, -1)), batches
                before_repeat = len(batches)
                code, repeated = request(paging_port, '/api/messages?before_uid=' + cursor)
                assert code == 200 and [m['uid'] for m in repeated['messages']] == [m['uid'] for m in second['messages']]
                assert len(header_batches(cmd_base)) == before_repeat, header_batches(cmd_base)

                code, third = request(paging_port, '/api/messages?before_uid=221')
                assert code == 200 and third['has_more'] is False and third['total'] == 120, third
                assert [m['uid'] for m in third['messages']] == [str(uid) for uid in range(220, 200, -1)], third
                assert header_batches(cmd_base)[-1] == list(range(220, 200, -1))
                code, empty = request(paging_port, '/api/messages?before_uid=201')
                assert code == 200 and empty['messages'] == [] and empty['has_more'] is False and empty['total'] == 120, empty
                code, gap = request(paging_port, '/api/messages?before_uid=275')
                assert code == 200 and [m['uid'] for m in gap['messages']] == [str(uid) for uid in range(274, 224, -1)], gap

                code, big = request(paging_port, '/api/messages?limit=500')
                assert code == 200 and len(big['messages']) == 120 and big['has_more'] is False and big['total'] == 120, big
                code, clamped = request(paging_port, '/api/messages?limit=1000')
                assert code == 200 and len(clamped['messages']) == 120 and clamped['total'] == 120, clamped
                for bad in ('0', 'abc', '10000', '-1'):
                    code, error = request(paging_port, '/api/messages?limit=' + bad)
                    assert code == 400 and 'Invalid page limit' in error['error'], (bad, code, error)
                for bad in ('abc', '0', '4294967296', '99999999999'):
                    code, error = request(paging_port, '/api/messages?before_uid=' + bad)
                    assert code == 400 and 'Invalid before_uid' in error['error'], (bad, code, error)
                print('PASS: message list pages newest-first with before_uid/limit and lazy per-page header fetches')

                code, found = request(paging_port, '/api/messages?q=' + urllib.parse.quote('batch 2'))
                assert code == 200 and found['total'] == 99 and found['has_more'] is True, found
                assert [m['uid'] for m in found['messages']] == [str(uid) for uid in range(299, 249, -1)], found
                code, found2 = request(paging_port, '/api/messages?q=' + urllib.parse.quote('batch 2') + '&before_uid=250')
                assert code == 200 and found2['total'] == 99 and found2['has_more'] is False, found2
                assert [m['uid'] for m in found2['messages']] == [str(uid) for uid in range(249, 200, -1)], found2
                code, marked = request(paging_port, '/api/message/290/seen', 'POST',
                                       {'Content-Type': 'application/json'}, json.dumps({'seen': True}))
                assert code == 200 and marked == {'ok': True, 'uid': '290', 'seen': True}, marked
                code, page1_seen = request(paging_port)
                assert code == 200 and next(m for m in page1_seen['messages'] if m['uid'] == '290')['seen'] is True, page1_seen
                code, search_seen = request(paging_port, '/api/messages?q=' + urllib.parse.quote('batch 290'))
                assert code == 200 and search_seen['messages'][0]['uid'] == '290' and search_seen['messages'][0]['seen'] is True, search_seen
                print('PASS: search results use the same pagination and reflect read-state changes')

                with state.lock:
                    state.messages[321] = (
                        b'From: New Sender <new@example.test>\r\nTo: reader@example.test\r\n'
                        b'Subject: batch 321 new\r\nDate: Fri, 11 Dec 2026 13:00:00 +0800\r\n'
                        b'Content-Type: text/plain; charset=utf-8\r\n\r\nnew body\r\n')
                def new_mail():
                    code, data = request(paging_port, '/api/messages?limit=100')
                    return data if code == 200 and data.get('total') == 121 and data.get('last_success') else None
                window = until(new_mail, 'new mail visible in refreshed window', timeout=10)
                assert [m['uid'] for m in window['messages']][:2] == ['321', '320'], window['messages'][:2]
                assert len(window['messages']) == 100 and window['has_more'] is True, window
                assert any(batch == [321] for batch in header_batches(cmd_base)), header_batches(cmd_base)
                code, tail = request(paging_port, '/api/messages?before_uid=221')
                assert code == 200 and tail['total'] == 121 and tail['has_more'] is False, tail
                assert [m['uid'] for m in tail['messages']] == [str(uid) for uid in range(220, 200, -1)], tail
                print('PASS: new mail joins the refreshed window and older pages keep their cursor')
            finally:
                stop(process)
        with state.lock:
            state.seen.clear()
            state.messages = {101: sample_message()}

        # New-mail notifications: one endpoint reports the newest five headers of
        # every ready account, reuses the list refresh interval and skips accounts
        # that are not fully configured.
        with state.lock:
            state.messages = {}
            for uid in range(501, 508):
                state.messages[uid] = (
                    b'From: Notify %d <notify%d@example.test>\r\nTo: reader@example.test\r\n'
                    b'Subject: notify %d\r\nDate: Fri, 11 Dec 2026 10:00:00 +0800\r\n'
                    b'Content-Type: text/plain; charset=utf-8\r\n\r\nnotify body %d\r\n' % (uid, uid, uid, uid))
            state.seen.add(506)
            state.folder_messages['Work/Projects'] = {
                901: b'From: boss@example.test\r\nSubject: project plan\r\n\r\nhello\r\n'
            }
        notify_port = unused_port()
        notify_config = temp / 'notify.ini'
        write_config(notify_config, imap.server_address[1], notify_port)
        notify_config.write_text(notify_config.read_text(encoding='utf-8-sig')
            .replace('refresh_interval = 1', 'refresh_interval = 2'), encoding='utf-8')
        notify_log = temp / 'notify.log'
        with notify_log.open('wb') as output:
            process = launch(executable, notify_config, temp, output)
            try:
                def notify_ready():
                    code, data = request(notify_port, '/api/notifications')
                    accounts = data.get('accounts') if code == 200 else None
                    return data if accounts and accounts[0].get('total') == 7 and accounts[0].get('messages') else None
                ready = until(notify_ready, 'notifications endpoint initial refresh')
                account = ready['accounts'][0]
                assert account['section'] == 'imap' and account['name'] == '' and account['account'] == 'reader@example.test', account
                assert account['mailbox'] == 'INBOX' and account['error'] == '', account
                assert account['total'] == 7 and len(account['messages']) == 5, account
                assert [m['uid'] for m in account['messages']] == ['507', '506', '505', '504', '503'], account
                assert account['messages'][0]['subject'] == 'notify 507', account['messages'][0]
                assert account['messages'][0]['from'] == 'Notify 507 <notify507@example.test>', account['messages'][0]
                assert account['messages'][1]['seen'] is True and account['messages'][0]['seen'] is False, account['messages'][:2]
                assert set(account['messages'][0]) == {'uid', 'subject', 'from', 'date', 'seen'}, account['messages'][0]

                cached_searches = state.searches
                for _ in range(3):
                    assert request(notify_port, '/api/notifications')[0] == 200
                assert state.searches == cached_searches, (cached_searches, state.searches)

                with state.lock:
                    state.messages[508] = (
                        b'From: Notify 508 <notify508@example.test>\r\nTo: reader@example.test\r\n'
                        b'Subject: notify 508\r\nDate: Fri, 11 Dec 2026 11:00:00 +0800\r\n'
                        b'Content-Type: text/plain; charset=utf-8\r\n\r\nnotify body 508\r\n')
                def notified_new():
                    code, data = request(notify_port, '/api/notifications')
                    if code != 200 or not data.get('accounts'):
                        return None
                    current = data['accounts'][0]
                    return current if current.get('total') == 8 and current.get('messages') and current['messages'][0]['uid'] == '508' else None
                updated = until(notified_new, 'notifications refresh after the minimum interval', timeout=10)
                assert [m['uid'] for m in updated['messages']] == ['508', '507', '506', '505', '504'], updated
                print('PASS: notifications endpoint returns newest five headers, throttles refreshes and picks up new mail')
            finally:
                stop(process)

        multi_notify_port = unused_port()
        multi_notify_config = temp / 'notify-multi.ini'
        multi_notify_config.write_text(
            account_section('imap', imap.server_address[1]) + '\n' +
            account_section('imap.Work', imap.server_address[1], mailbox='Work/Projects') + '\n' +
            account_section('imap.Empty', imap.server_address[1], server='', username='', password='') + '\n' +
            http_section(multi_notify_port), encoding='utf-8-sig')
        with log_path.open('wb') as output:
            process = launch(executable, multi_notify_config, temp, output)
            try:
                def multi_notify_ready():
                    code, data = request(multi_notify_port, '/api/notifications')
                    accounts = data.get('accounts') if code == 200 else None
                    return data if accounts and len(accounts) == 2 and all(a.get('messages') for a in accounts) else None
                data = until(multi_notify_ready, 'multi-account notifications')
                assert [a['section'] for a in data['accounts']] == ['imap', 'imap.Work'], data['accounts']
                work = data['accounts'][1]
                assert work['name'] == 'Work' and work['mailbox'] == 'Work/Projects', work
                assert work['account'] == 'reader@example.test', work
                assert [m['uid'] for m in work['messages']] == ['901'] and work['messages'][0]['subject'] == 'project plan', work
                assert 'imap.Empty' not in json.dumps(data)
                print('PASS: notifications cover every ready account and skip unconfigured ones')
            finally:
                stop(process)
        with state.lock:
            state.seen.clear()
            state.messages = {101: sample_message()}

        write_config(config, imap.server_address[1], http_port)
        config.write_text(config.read_text(encoding='utf-8-sig').replace('refresh_interval = 1', 'refresh_interval = 0'), encoding='utf-8')
        with log_path.open('wb') as output:
            process = launch(executable, config, temp, output)
            try:
                until(lambda: request(http_port)[1].get('last_success'), 'invalid value repaired at startup')
            finally:
                stop(process)
        repaired_config = config.read_text(encoding='utf-8')
        assert 'refresh_interval = 30' in repaired_config and 'refresh_interval = 0' not in repaired_config, repaired_config
        assert 'refresh_interval is invalid; using default 30' in log_path.read_text(encoding='utf-8', errors='replace')
        print('PASS: invalid refresh_interval in config.ini is repaired to its default instead of refusing to start')
        imap.shutdown()
    print('ALL INTEGRATION CHECKS PASSED')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', help='Path to the application built by CMake')
    run(find_executable(parser.parse_args().exe))
