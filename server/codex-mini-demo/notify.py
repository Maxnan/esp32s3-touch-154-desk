"""Codex notify adapter. Add to Windows ~/.codex/config.toml:
notify = ["python", "C:\\path\\to\\codex-mini-demo\\notify.py"]
Codex passes a JSON object as the final argv argument.
"""
import json
import sys
import urllib.request

if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(0)
    try:
        event = json.loads(sys.argv[-1])
        if event.get('type') != 'agent-turn-complete':
            sys.exit(0)
        payload = json.dumps({
            'type': 'completed',
            'host': 'Windows',
            'message': (event.get('last-assistant-message') or 'Codex 本轮任务结束')[:160],
        }, ensure_ascii=False).encode('utf-8')
        req = urllib.request.Request('http://127.0.0.1:8765/api/events', payload,
                                     {'Content-Type': 'application/json'}, method='POST')
        urllib.request.urlopen(req, timeout=2).close()
    except Exception as exc:
        print('Codex notify demo:', exc, file=sys.stderr)
