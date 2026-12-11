// One worker runs ONE cpplet invocation: the compiler keeps process-wide
// state, and terminating the worker is the only way to stop a guest loop.
// The page compiles the WebAssembly module once and hands it to each worker.
importScripts(new URL('cpplet.js', self.location.href).href);

const MAX_PROGRAM_OUTPUT = 256 * 1024;   // characters sent to the page
const MAX_DUMP_OUTPUT = 400 * 1024;
const FLUSH_MS = 40;
const MARKER = '__playground_user_code';

self.onmessage = async ({ data: job }) => {
    try {
        await run(job);
    } catch (e) {
        self.postMessage({ type: 'crash', message: String(e && e.message || e) });
    }
};

async function run({ module, std, source, mode }) {
    const dump = mode !== 'execute';
    const sink = dump ? collector() : streamer();

    const cpplet = await createCpplet({
        instantiateWasm(imports, done) {
            WebAssembly.instantiate(module, imports).then((instance) => done(instance, module));
            return {};
        },
        getPreloadedPackage: () => std,
        stdin: () => null,
        stdout: (byte) => sink.push('out', byte),
        stderr: (byte) => sink.push('err', byte),
    });

    cpplet.FS.writeFile('/main.cpp', dump ? markUserCode(source) : source);
    const started = performance.now();
    let code;
    try {
        code = cpplet.callMain(['--diag-paths', '-I', '/std', `--${mode}`, '/main.cpp']);
    } catch (e) {
        if (e && typeof e.status === 'number') code = e.status;
        else throw e;
    }
    const ms = performance.now() - started;

    if (dump) {
        const { out, err } = sink.text();
        if (code === 0 && out) {
            const view = userPart(mode, out, source);
            self.postMessage({ type: 'output', stream: 'out', text: view.text });
            if (view.hidden) self.postMessage({ type: 'hidden', count: view.hidden });
        }
        if (err) self.postMessage({ type: 'output', stream: 'err', text: err });
    } else {
        sink.flush();
    }
    self.postMessage({ type: 'done', code, ms });
}

// Program output: forwarded in batches while the program is still running.
function streamer() {
    const decoders = { out: new TextDecoder(), err: new TextDecoder() };
    let stream = 'out', bytes = [], last = performance.now(), sent = 0;
    const flush = () => {
        last = performance.now();
        if (!bytes.length) return;
        const text = decoders[stream].decode(new Uint8Array(bytes), { stream: true });
        bytes = [];
        if (sent >= MAX_PROGRAM_OUTPUT) return;
        sent += text.length;
        self.postMessage({ type: 'output', stream, text });
        if (sent >= MAX_PROGRAM_OUTPUT) self.postMessage({ type: 'truncated' });
    };
    return {
        push(to, byte) {
            if (sent >= MAX_PROGRAM_OUTPUT) return;
            if (to !== stream) { flush(); stream = to; }
            bytes.push(byte);
            if (byte === 10 && performance.now() - last > FLUSH_MS || bytes.length > 4096) flush();
        },
        flush,
    };
}

function collector() {
    const chunks = { out: [], err: [] }, tail = { out: [], err: [] };
    const spill = (s) => { chunks[s].push(new Uint8Array(tail[s])); tail[s] = []; };
    const join = (s) => {
        spill(s);
        const decoder = new TextDecoder();
        return chunks[s].map((c) => decoder.decode(c, { stream: true })).join('');
    };
    return {
        push(s, byte) { if (tail[s].push(byte) === 65536) spill(s); },
        text: () => ({ out: join('out'), err: join('err') }),
    };
}

// A dump of a program that includes <vector> is megabytes of std/. Declare a
// marker right after the last #include; `#line` keeps the numbering intact.
function markUserCode(source) {
    const lines = source.split('\n');
    let last = -1;
    lines.forEach((line, i) => { if (/^\s*#\s*include\b/.test(line)) last = i; });
    if (last < 0) return source;
    lines.splice(last + 1, 0, `struct ${MARKER};`, `#line ${last + 2}`);
    return lines.join('\n');
}

function userPart(mode, text, source) {
    const result = mode === 'dump-ast' ? afterMarker(text) : namedInSource(mode, text, source);
    if (result.text.length > MAX_DUMP_OUTPUT) {
        result.text = result.text.slice(0, MAX_DUMP_OUTPUT) + '\n…';
    }
    return result;
}

// The tree's top-level declarations are its blocks at indent 2.
function afterMarker(text) {
    const at = text.indexOf(MARKER);
    if (at < 0) return { text, hidden: 0 };
    const from = text.indexOf('\n  (', at) + 1;
    const head = text.slice(0, text.indexOf('\n') + 1);
    const hidden = (text.slice(0, at).match(/^ {2}\(/gm) || []).length - 1;
    return { text: from ? head + text.slice(from) : head, hidden };
}

// Tree IR and instantiations are lists of named definitions; keep those whose
// outermost name the source spells as its own: not as `std::name`, a member
// access, or a word in a comment, a literal or an #include.
function namedInSource(mode, text, source) {
    const start = mode === 'dump-tree-ir' ? /^ {2}\(\w+ ([^\s)]+)/ : /^== Instance: (.+) ==$/;
    const own = source
        .replace(/\/\/.*|\/\*[\s\S]*?\*\/|"(?:\\.|[^"\\\n])*"|^\s*#.*/gm, ' ')
        .replace(/\bstd(?:\s*::\s*\w+)+|(?:\.|->)\s*[A-Za-z_]\w*/g, ' ');
    const words = new Set(own.match(/[A-Za-z_]\w*/g));
    const kept = [];
    let hidden = 0, block = null;
    for (const line of text.split('\n')) {
        const name = start.exec(line);
        if (name) {
            const outer = /^~?(\w*)/.exec(name[1])[1];
            block = outer !== 'std' && words.has(outer) ? [line] : null;
            if (block) kept.push(block); else ++hidden;
        } else if (block) {
            block.push(line);
        }
    }
    return { text: kept.map((b) => b.join('\n').trimEnd()).join('\n\n'), hidden };
}
