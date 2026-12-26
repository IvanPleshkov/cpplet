#!/usr/bin/env python3
"""A `cpplet` for tools/diff-fuzz-selftest.sh: g++ behind cpplet's command
line, wrong in known ways. A program that calls `mark_<defect>` meets the
defect, `mark_beside` only when it also has a `neighbour`; the role (tip, base, good or a number) says who has it."""
import hashlib
import os
import pickle
import re
import signal
import subprocess
import sys
import tempfile
import time

role, args = sys.argv[1], sys.argv[2:]
path = args[-1]
backend = 'c' if '--backend=c' in args else 'interp'
with open(path) as f:
    text = f.read()
marks = set(re.findall(r'(?<!int )\bmark_(\w+)\(\)', text))
number = int(role) if role.isdigit() else None


def line_of(mark):
    call = re.compile(rf'(?<!int )\bmark_{mark}\(\)')
    return next(i + 1 for i, l in enumerate(text.split('\n')) if call.search(l))


def refuse(mark):
    print(f"<unknown>:{line_of(mark)}:7: error: the name 'mark_{mark}' is not to my taste", file=sys.stderr)
    sys.exit(1)


tip = role == 'tip'
flawed = tip or role == 'base'
for mark in ('loud', 'uncalled'):
    if flawed and mark in marks:
        refuse(mark)
if 'later' in marks and role == 'base':
    refuse('later')
if tip and 'crash' in marks:
    os.kill(os.getpid(), signal.SIGSEGV)
if tip and 'hang' in marks:
    time.sleep(1000)
wrong = tip and marks & {'regression', 'later'} or tip and 'beside' in marks and 'neighbour' in text or flawed and 'silent' in marks or flawed and backend == 'c' and 'backend' in marks \
    or number is not None and number >= 3 and 'regression' in marks

# Tip and base are asked the same: g++ answers a text once.
memory = os.path.join(os.environ.get('FAKE_MEMORY') or tempfile.gettempdir(), 'fake-' + hashlib.sha256(text.encode()).hexdigest()[:20])
try:
    with open(memory, 'rb') as f:
        rc, out = pickle.load(f)
except (OSError, EOFError, pickle.UnpicklingError):
    exe = tempfile.mktemp(prefix='fake-')
    if subprocess.run(['g++', '-std=c++23', '-w', '-o', exe, path], stderr=subprocess.DEVNULL).returncode:
        rc, out = None, b''
    else:
        r = subprocess.run([exe], stdout=subprocess.PIPE)
        rc, out = r.returncode, r.stdout
        os.unlink(exe)
    if os.environ.get('FAKE_MEMORY'):
        with open(memory, 'wb') as f:
            pickle.dump((rc, out), f)
if rc is None:
    print('<unknown>:1:1: error: g++ says no', file=sys.stderr)
    sys.exit(1)
if wrong:                                       # the answer of every check that prints 777
    if out:
        out = out.replace(b'777', b'778')
    else:
        rc = rc % 100 + 3
sys.stdout.buffer.write(out)
sys.stdout.flush()
sys.exit(rc)
