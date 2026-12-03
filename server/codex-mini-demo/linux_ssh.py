"""Read-only SSH polling of existing Ubuntu Codex JSONL sessions.
No installed agent or background service on Ubuntu required (existing SSH access is needed).
"""
import json
import os
import shlex
import subprocess
import time
from pathlib import PurePosixPath


class LinuxPoller:
    def __init__(self, target, ssh_key='', interval=8):
        self.target = target.strip()
        self.ssh_key = ssh_key.strip()
        self.interval = interval
        self.seen = set()
        self.ready = False
        self.last_check = None
        self.error = None
        self.active = []

    def _ssh(self, cmd, timeout=12):
        # BatchMode prevents unattended password prompts; ssh key is strongly recommended.
        args = ['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=4',
                '-o', 'StrictHostKeyChecking=yes']
        if self.ssh_key:
            args.extend(['-i', self.ssh_key])
        args.extend([self.target, cmd])
        creationflags = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
        r = subprocess.run(args, capture_output=True, text=True, encoding='utf-8',
                           errors='replace', timeout=timeout, creationflags=creationflags)
        if r.returncode:
            raise RuntimeError((r.stderr or r.stdout or f'SSH exit {r.returncode}').strip()[:260])
        return r.stdout

    def scan(self):
        # find + tail are standard Ubuntu utilities; no Python or daemon required remotely.
        # Only recent session files, at most 12; bounded output avoids transferring whole transcripts.
        listing = self._ssh("find ~/.codex/sessions -type f -name '*.jsonl' -mmin -120 -printf '%T@ %p\\n' 2>/dev/null | sort -nr | head -12")
        paths = []
        for row in listing.splitlines():
            parts = row.split(' ', 1)
            if len(parts) == 2 and parts[1].startswith('/'):
                paths.append(parts[1])
        if not paths:
            self.last_check = int(time.time())
            self.error = None
            self.active = []
            self.ready = True
            return []
        # Escape filenames as shell args and prefix every JSONL record with its file path.
        command = "for f in " + ' '.join(shlex.quote(p) for p in paths) + "; do tail -n 80 \"$f\" | sed \"s|^|$f\\t|\"; done"
        raw = self._ssh(command, timeout=22)
        matches = []
        session_states = {}
        for line in raw.splitlines():
            if '\t' not in line:
                continue
            path, txt = line.split('\t', 1)
            try:
                entry = json.loads(txt)
            except json.JSONDecodeError:
                continue
            if entry.get('type') != 'event_msg':
                continue
            payload = entry.get('payload') or {}
            kind = payload.get('type')
            if kind not in ('task_complete', 'turn_aborted'):
                continue
            # Codex task_complete denotes end of a turn, not guaranteed successful tests.
            identity = (path, entry.get('timestamp'), kind, payload.get('turn_id') or payload.get('last_agent_message','')[:90])
            session_states[path] = kind
            if identity in self.seen:
                continue
            matches.append((identity, {
                'type': 'completed' if kind=='task_complete' else 'fail',
                'host': 'Ubuntu',
                'message': ('Linux Codex 本轮任务结束' if kind=='task_complete' else 'Linux Codex 本轮执行中断'),
                'session': PurePosixPath(path).stem[:80],
                'timestamp': int(time.time()),
            }))
        # First scan sets baseline to prevent replaying historic completions as new popups.
        fresh = [event for identity, event in matches] if self.ready else []
        for identity, _ in matches:
            self.seen.add(identity)
        if len(self.seen) > 5000:
            self.seen = set(list(self.seen)[-2500:])
        self.ready = True
        self.last_check = int(time.time())
        self.error = None
        self.active = [{'session': PurePosixPath(p).stem[:80], 'status':'最近有记录（非实时运行确认）'} for p in paths[:6]]
        return fresh
