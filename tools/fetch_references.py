# SPDX-License-Identifier: GPL-3.0-only
# Copyright 2026 IT-EXPRESS Bayern and LunarBridge contributors.
"""Download pinned upstream test inputs; verify every file before using it."""
import hashlib
import json
import os
from pathlib import Path
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = Path(__file__).resolve().parents[1]


def download(url, attempts=8):
    """Fetch one URL; back off on rate limits and transient server errors."""
    headers = {'User-Agent': 'LunarBridge-source-validation/0.1'}
    # CI passes its own token: authenticated raw requests get a separate,
    # higher rate limit than a shared runner address. It goes to GitHub only.
    token = os.environ.get('GITHUB_TOKEN')
    if token and urllib.parse.urlsplit(url).hostname == 'raw.githubusercontent.com':
        headers['Authorization'] = 'Bearer ' + token
    request = urllib.request.Request(url, headers=headers)
    for attempt in range(attempts):
        try:
            with urllib.request.urlopen(request, timeout=35) as response:
                return response.read()
        except urllib.error.HTTPError as error:
            if error.code != 429 and error.code < 500 or attempt == attempts - 1:
                raise
            retry_after = error.headers.get('Retry-After', '')
            delay = int(retry_after) if retry_after.isdigit() else 2 ** (attempt + 1)
        except urllib.error.URLError:
            if attempt == attempts - 1:
                raise
            delay = 2 ** (attempt + 1)
        time.sleep(min(delay, 120))


manifest = json.loads((ROOT / 'tests/reference-manifest.json').read_text(encoding='utf-8'))
base = (ROOT / 'tests/.references').resolve()
for entry in manifest['files']:
    target = (base / entry['path']).resolve()
    if base not in target.parents:
        raise ValueError('Reference path escapes test directory')
    if target.exists() and hashlib.sha256(target.read_bytes()).hexdigest() == entry['sha256']:
        print('VERIFIED cached ' + entry['path'])
        continue
    data = download(entry['url'])
    if hashlib.sha256(data).hexdigest() != entry['sha256']:
        raise ValueError('SHA256 mismatch: ' + entry['path'])
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data)
    print('VERIFIED ' + entry['path'])
print('External test references retain their upstream licenses; they are not vendored project source.')
