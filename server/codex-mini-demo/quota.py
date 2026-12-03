"""Read real Codex rate limits over official app-server stdio JSON-RPC.
No auth files are read or sent to the browser.
"""
import json
import os
import queue
import shutil
import subprocess
import threading
import time
from datetime import datetime, timezone


def _command():
    override = os.getenv('CODEX_COMMAND', '').strip()
    if override:
        # Explicit path only, no parsing of arbitrary shell command strings.
        executable = override
    else:
        executable = (shutil.which('codex.cmd') if os.name == 'nt' else None) or shutil.which('codex')
    if not executable:
        raise RuntimeError('找不到 codex 命令。请先在 PowerShell 执行 codex --version。')
    if os.name == 'nt' and executable.lower().endswith(('.cmd', '.bat')):
        return [os.environ.get('ComSpec', 'cmd.exe'), '/d', '/c', f'"{executable}" app-server']
    return [executable, 'app-server']


def _request(p, data):
    p.stdin.write(json.dumps(data, ensure_ascii=False) + '\n')
    p.stdin.flush()


def get_real_quota(timeout=18):
    args = _command()
    flags = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
    p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, text=True, encoding='utf-8',
                         errors='replace', bufsize=1, creationflags=flags)
    q = queue.Queue()
    def reader():
        try:
            for line in p.stdout:
                try:
                    q.put(json.loads(line))
                except json.JSONDecodeError:
                    continue
        except Exception as exc:
            q.put({'_read_error': str(exc)})
        finally:
            q.put({'_eof': True})
    threading.Thread(target=reader, daemon=True).start()
    deadline = time.monotonic() + timeout

    def expect(rid):
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError(f'Codex App Server {timeout}s 内没有返回结果')
            try:
                msg = q.get(timeout=left)
            except queue.Empty:
                raise TimeoutError(f'Codex App Server {timeout}s 内没有返回结果')
            if msg.get('_eof'):
                raise RuntimeError('Codex App Server 提前退出；可在 PowerShell 手动运行 codex app-server 检查。')
            if msg.get('_read_error'):
                raise RuntimeError(msg['_read_error'])
            if msg.get('id') == rid:
                if msg.get('error'):
                    raise RuntimeError(str(msg['error'])[:600])
                return msg.get('result') or {}

    try:
        _request(p, {'id':1,'method':'initialize', 'params':{'clientInfo':{'name':'codex-mini-monitor','version':'0.2.0'}}})
        expect(1)
        _request(p, {'method':'initialized', 'params':{}})
        _request(p, {'id':2,'method':'account/rateLimits/read', 'params':{}})
        result = expect(2)
        raw = result.get('rateLimits') or {}
        by_id = result.get('rateLimitsByLimitId') or {}
        if isinstance(by_id, dict) and isinstance(by_id.get('codex'), dict):
            raw = by_id['codex']
        if not raw and isinstance(by_id, dict):
            raw = next((x for x in by_id.values() if isinstance(x, dict)), {})
        windows = [raw.get('primary'),raw.get('secondary')]
        windows = [w for w in windows if isinstance(w, dict)]
        five = next((w for w in windows if w.get('windowDurationMins') == 300), None)
        week = next((w for w in windows if w.get('windowDurationMins') == 10080), None)
        # Avoid guessing when a window size differs; tell the user what was returned.
        if not five and not week:
            raise RuntimeError('额度接口有返回，但没有 300/10080 分钟的窗口，请检查 Codex 登录账号及实际返回。')
        def window(w):
            if not w: return None
            used = max(0, min(100, int(w['usedPercent'])))
            return {'used':used, 'remaining':100-used,
                    'reset_at':w.get('resetsAt'), 'duration_mins':w.get('windowDurationMins')}
        return {'source':'real','five':window(five),'week':window(week),
                'fetched_at':int(time.time()),'plan':raw.get('planType')}
    finally:
        try:
            p.stdin.close()
        except Exception:
            pass
        if p.poll() is None:
            p.terminate()
        try:
            p.wait(timeout=2)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=2)


if __name__ == '__main__':
    try:
        print(json.dumps(get_real_quota(), ensure_ascii=False, indent=2))
    except Exception as e:
        print('额度读取失败:',e)
        raise SystemExit(1)
