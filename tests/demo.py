"""Serve a temporary fake mailbox for browser checks; never edits the user's config.ini."""
from integration import ImapServer, MockImap, MailState, PNG_BYTES, find_executable, launch, stop, write_config
from pathlib import Path
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import tempfile
import threading


class ImageHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != '/sample.png':
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header('Content-Type', 'image/png')
        self.send_header('Content-Length', str(len(PNG_BYTES)))
        self.end_headers()
        self.wfile.write(PNG_BYTES)

    def log_message(self, *args):
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, default=18080)
    parser.add_argument('--image-port', type=int, default=18081)
    parser.add_argument('--exe', help='Path to the application built by CMake')
    parser.add_argument('--duration', type=int, help='Stop automatically after this many seconds')
    args = parser.parse_args()
    with ImapServer(('127.0.0.1', 0), MockImap) as imap, ThreadingHTTPServer(('127.0.0.1', args.image_port), ImageHandler) as images, tempfile.TemporaryDirectory(prefix='email-browser-demo-') as temp:
        imap.state = MailState('http://127.0.0.1:%d/sample.png' % args.image_port)
        threading.Thread(target=imap.serve_forever, daemon=True).start()
        threading.Thread(target=images.serve_forever, daemon=True).start()
        config = Path(temp) / 'config.ini'
        write_config(config, imap.server_address[1], args.port)
        print('Temporary demo mailbox at http://localhost:%d' % args.port, flush=True)
        process = launch(find_executable(args.exe), config, temp, None)
        timer = threading.Timer(args.duration, lambda: stop(process)) if args.duration else None
        if timer:
            timer.daemon = True
            timer.start()
        try:
            process.wait()
        except KeyboardInterrupt:
            stop(process)
        finally:
            if timer:
                timer.cancel()
            stop(process)
            imap.shutdown()
            images.shutdown()


if __name__ == '__main__':
    main()
