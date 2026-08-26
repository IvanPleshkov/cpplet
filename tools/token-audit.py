#!/usr/bin/env python3
"""token-audit.py — where do an agent wave's tokens go?

Reads Claude Code transcripts (the sub-agent files
~/.claude/projects/<project>/<session>/subagents/agent-*.jsonl, or a session
.jsonl) and prints, per transcript: model, turns, output tokens, fresh input
tokens (uncached), cache-read tokens, peak context — then totals by model and
tool-result BYTES by category (Read / cat / grep / make / dump / suite …),
i.e. what actually filled the context. Bash calls are classified by command.

    tools/token-audit.py [--since YYYY-MM-DD] [--per-agent] <files...>

`--per-agent` adds each transcript's top result categories and its four
largest single tool results (the things to make smaller or stop reading).
Baseline 2026-08-23..26 (56 agents): result bytes were 33 % `cat`, 28 % Read,
12 % grep, 6 % make (the 8 KB link line, now silenced), 4.5 % dumps; Opus
fix agents ran 100–400 turns at 150–270 K context."""
import json, sys, re, os, collections, datetime

def classify_bash(cmd):
    c = cmd.strip()
    if re.search(r'run-unit\.sh|--suite', c): return 'bash:suite'
    if re.search(r'run-std\.sh', c): return 'bash:std-suite'
    if re.search(r'run-one\.sh|cpplet-test ', c): return 'bash:run-one'
    if re.search(r'\bmake\b', c): return 'bash:make'
    if re.search(r'--dump-', c): return 'bash:dump'
    if re.search(r'--execute', c): return 'bash:execute'
    if re.search(r'\bgh\b', c): return 'bash:gh'
    if re.search(r'\bgit\b', c): return 'bash:git'
    if re.search(r'\bgrep\b|\brg\b', c): return 'bash:grep'
    if re.search(r'\bcat\b|\bsed -n|\bhead\b|\btail\b', c): return 'bash:cat'
    return 'bash:other'

def main():
    args = sys.argv[1:]
    since = None; per_agent = False
    if '--since' in args:
        i = args.index('--since'); since = args[i+1]; del args[i:i+2]
    if '--per-agent' in args:
        per_agent = True; args.remove('--per-agent')
    rows = []
    agg_tool_calls = collections.Counter(); agg_tool_bytes = collections.Counter()
    agg_by_model = collections.defaultdict(lambda: collections.Counter())
    for path in args:
        st = os.stat(path)
        mtime = datetime.datetime.fromtimestamp(st.st_mtime)
        if since and mtime.strftime('%Y-%m-%d') < since: continue
        turns = 0; out = 0; fresh = 0; cread = 0; peak = 0; model = '?'
        tool_calls = collections.Counter(); tool_bytes = collections.Counter()
        id2tool = {}; task = ''; biggest = []
        with open(path, 'r', errors='replace') as f:
            for line in f:
                try: o = json.loads(line)
                except Exception: continue
                m = o.get('message') or {}
                if o.get('type') == 'user' and not task:
                    c = m.get('content')
                    if isinstance(c, str): task = c[:90]
                    elif isinstance(c, list):
                        for b in c:
                            if isinstance(b, dict) and b.get('type') == 'text': task = b['text'][:90]; break
                if o.get('type') == 'assistant':
                    u = m.get('usage') or {}
                    if u:
                        turns += 1
                        model = m.get('model', model)
                        o_t = u.get('output_tokens', 0); out += o_t
                        fi = u.get('input_tokens', 0) + u.get('cache_creation_input_tokens', 0)
                        cr = u.get('cache_read_input_tokens', 0)
                        fresh += fi; cread += cr; peak = max(peak, fi + cr)
                    for b in (m.get('content') or []):
                        if isinstance(b, dict) and b.get('type') == 'tool_use':
                            name = b.get('name'); inp = b.get('input') or {}
                            key = name
                            if name == 'Bash': key = classify_bash(inp.get('command', ''))
                            id2tool[b.get('id')] = (key, (inp.get('command') or inp.get('file_path') or inp.get('pattern') or '')[:80])
                            tool_calls[key] += 1
                if o.get('type') == 'user':
                    c = m.get('content')
                    if isinstance(c, list):
                        for b in c:
                            if isinstance(b, dict) and b.get('type') == 'tool_result':
                                cont = b.get('content')
                                if isinstance(cont, list):
                                    n = sum(len(x.get('text', '')) for x in cont if isinstance(x, dict))
                                else: n = len(cont or '')
                                key, desc = id2tool.get(b.get('tool_use_id'), ('?', ''))
                                tool_bytes[key] += n
                                biggest.append((n, key, desc))
        rows.append(dict(path=os.path.basename(path), mtime=mtime, model=model, turns=turns, out=out,
                         fresh=fresh, cread=cread, peak=peak, calls=tool_calls, tbytes=tool_bytes,
                         task=task, biggest=sorted(biggest, reverse=True)[:4]))
        agg_tool_calls.update(tool_calls); agg_tool_bytes.update(tool_bytes)
        agg_by_model[model].update(dict(turns=turns, out=out, fresh=fresh, cread=cread, n=1))
    rows.sort(key=lambda r: r['mtime'])
    print(f"{'when':<12}{'model':<24}{'turns':>6}{'out_k':>7}{'fresh_k':>9}{'cread_k':>9}{'peak_k':>7}  task")
    for r in rows:
        print(f"{r['mtime'].strftime('%m-%d %H:%M'):<12}{r['model'][:23]:<24}{r['turns']:>6}{r['out']/1000:>7.0f}{r['fresh']/1000:>9.0f}{r['cread']/1000:>9.0f}{r['peak']/1000:>7.0f}  {r['task'][:70]!r}")
        if per_agent:
            tb = sorted(r['tbytes'].items(), key=lambda kv: -kv[1])[:6]
            print("      bytes: " + ", ".join(f"{k}={v//1000}K" for k, v in tb))
            print("      calls: " + ", ".join(f"{k}={v}" for k, v in sorted(r['calls'].items(), key=lambda kv: -kv[1])[:8]))
            for n, key, desc in r['biggest']:
                print(f"      big: {n//1000:>5}K {key:<16} {desc!r}")
    print("\n=== by model")
    for m, c in agg_by_model.items():
        print(f"{m:<26} agents={c['n']:>3} turns={c['turns']:>5} out={c['out']/1000:>7.0f}K fresh_in={c['fresh']/1000:>8.0f}K cache_read={c['cread']/1000:>9.0f}K")
    tot = sum(agg_tool_bytes.values()) or 1
    print("\n=== tool-result bytes by category (all selected agents)")
    for k, v in sorted(agg_tool_bytes.items(), key=lambda kv: -kv[1])[:16]:
        print(f"{k:<18} {v/1000:>9.0f}K  {100*v/tot:5.1f}%  calls={agg_tool_calls[k]}")
main()
