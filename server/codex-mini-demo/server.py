"""Windows-only Codex dashboard backend, no pip requirements.
Run: py -3 server.py; visit http://127.0.0.1:8765
The server binds localhost only; do not expose without authentication.
"""
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
from pathlib import Path
from threading import Lock, Thread
from urllib.parse import urlsplit
import json
import os
import time
from quota import get_real_quota
from linux_ssh import LinuxPoller

ROOT = Path(__file__).resolve().parent
EVENTS = []
LOCK = Lock()
NEXT_ID = 0
CACHE_FILE = ROOT / 'quota-cache.json'

def load_cached_quota():
    try:
        data = json.loads(CACHE_FILE.read_text(encoding='utf-8'))
        if (data.get('source') == 'real'
                and isinstance((data.get('five') or {}).get('remaining'), (int, float))
                and isinstance((data.get('week') or {}).get('remaining'), (int, float))):
            data['source'] = 'cached'
            data['stale'] = True
            return data
    except (OSError, ValueError, TypeError, AttributeError):
        pass
    return {'source': 'unavailable', 'error': 'No valid cached quota'}

QUOTA = load_cached_quota()
LINUX = {'enabled':False,'status':'disabled','error':None,'last_check':None, 'recent':[]}
REFRESH_INTERVAL = max(30,int(os.getenv('QUOTA_REFRESH_SEC','180')))
LINUX_TARGET = os.getenv('LINUX_SSH_TARGET','').strip()
LINUX_KEY = os.getenv('LINUX_SSH_KEY','').strip()
POLL_INTERVAL = max(5,int(os.getenv('LINUX_POLL_SEC','10')))
last_refresh = 0
refresh_busy = False
poller = LinuxPoller(LINUX_TARGET, LINUX_KEY, POLL_INTERVAL) if LINUX_TARGET else None


def append_event(item):
    global NEXT_ID
    with LOCK:
        NEXT_ID += 1
        event = {
            'type':str(item.get('type','completed'))[:32],
            'message':str(item.get('message','Codex 本轮任务结束'))[:200],
            'host':str(item.get('host','Windows'))[:32],
            'session':str(item.get('session',''))[:80],
            'timestamp':int(time.time()),
            'id':NEXT_ID,
        }
        EVENTS.append(event)
        del EVENTS[:-100]
    return event



def refresh_quota():
    global QUOTA, last_refresh, refresh_busy

    with LOCK:
        if refresh_busy:
            return False
        refresh_busy = True

    def work():
        global QUOTA, last_refresh, refresh_busy

        try:
            updated = get_real_quota()
            if (
                updated.get('source') != 'real'
                or not isinstance(
                    (updated.get('five') or {}).get('remaining'),
                    (int, float)
                )
                or not isinstance(
                    (updated.get('week') or {}).get('remaining'),
                    (int, float)
                )
            ):
                raise ValueError("Incomplete real quota")

            updated['stale'] = False

            with LOCK:
                QUOTA = updated

            # ????????????
            try:
                temporary = CACHE_FILE.with_suffix('.tmp')
                temporary.write_text(
                    json.dumps(updated, ensure_ascii=False),
                    encoding='utf-8'
                )
                os.replace(temporary, CACHE_FILE)
            except OSError as exc:
                print("Quota cache write failed:", exc)

        except Exception as exc:
            error = str(exc)[:450]

            with LOCK:
                previous = dict(QUOTA)

                if (
                    isinstance(
                        (previous.get('five') or {}).get('remaining'),
                        (int, float)
                    )
                    and isinstance(
                        (previous.get('week') or {}).get('remaining'),
                        (int, float)
                    )
                ):
                    previous['source'] = 'cached'
                    previous['stale'] = True
                    previous['last_error'] = error
                    previous['last_attempt_at'] = int(time.time())
                    QUOTA = previous
                else:
                    QUOTA = {
                        'source': 'unavailable',
                        'error': error,
                        'last_attempt_at': int(time.time())
                    }

            print("Quota refresh failed:", error)

        finally:
            with LOCK:
                last_refresh = time.time()
                refresh_busy = False

    Thread(target=work, daemon=True).start()
    return True


def background():
    global LINUX
    linux_next = 0
    while True:
        now = time.time()
        if now - last_refresh >= REFRESH_INTERVAL:
            refresh_quota()
        if poller and now >= linux_next:
            linux_next = now + POLL_INTERVAL
            try:
                fresh = poller.scan()
                for event in fresh:
                    append_event(event)
                status = {'enabled':True,'status':'connected','last_check':poller.last_check,
                          'recent':poller.active,'error':None}
            except Exception as exc:
                status = {'enabled':True,'status':'error','last_check':poller.last_check,
                          'recent':poller.active,'error':str(exc)[:350]}
            with LOCK:
                LINUX = status
        time.sleep(1)


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        path = urlsplit(self.path).path
        if path in ('/', '/index.html'):
            return self.reply_json_or_html((ROOT/'index.html').read_bytes(), 'text/html; charset=utf-8')
        if path == '/api/quota':
            with LOCK:
                result = dict(QUOTA)
            return self.reply(200,'application/json; charset=utf-8', json.dumps(result,ensure_ascii=False).encode())
        if path == '/api/state':
            with LOCK:
                result = {'quota':dict(QUOTA), 'events': list(EVENTS[-30:]),
                          'linux': dict(LINUX),'refreshing':refresh_busy}
            return self.reply(200,'application/json; charset=utf-8',
                              json.dumps(result,ensure_ascii=False).encode())
        self.reply(404,'text/plain',b'Not found')

    def do_POST(self):
        path = urlsplit(self.path).path
        if path == '/api/refresh':
            queued = refresh_quota()
            return self.reply(202,'application/json',json.dumps({'queued':queued}).encode())
        if path != '/api/events':
            return self.reply(404,'text/plain',b'Not found')
        try:
            size = int(self.headers.get('Content-Length','0'))
            if not 0 < size <= 16384:
                raise ValueError('payload too large or empty')
            raw = json.loads(self.rfile.read(size))
            if not isinstance(raw,dict):
                raise ValueError('Expected JSON object')
            append_event(raw)
            self.reply(200,'application/json',b'{"ok":true}')
        except Exception as exc:
            self.reply(400,'text/plain; charset=utf-8',str(exc).encode())

    def reply_json_or_html(self,body,mime):
        self.reply(200,mime,body)

    def reply(self,code,mime,body):
        self.send_response(code)
        self.send_header('Content-Type',mime)
        self.send_header('Content-Length',str(len(body)))
        self.send_header('Cache-Control','no-store')
        self.send_header('X-Content-Type-Options','nosniff')
        self.end_headers()
        self.wfile.write(body)


if __name__ == '__main__':
    Thread(target=background,daemon=True).start()
    print('Codex Mini: http://127.0.0.1:8765')
    print('Quota: official Codex app-server. Linux SSH:',LINUX_TARGET or '(disabled)')
    print('Windows Codex login required; SSH polling requires key authentication.')
    print('Localhost only; Ctrl+C to stop.')
    ThreadingHTTPServer(('127.0.0.1',8765),Handler).serve_forever()
