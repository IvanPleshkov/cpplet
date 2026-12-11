// <cpplet-playground>: an editor wired to cpplet compiled to WebAssembly.
//
//   <script type="module" src="/cpplet/playground.js"></script>
//   <cpplet-playground lang="ru"></cpplet-playground>
//
// Every file is resolved next to this script, so the folder works under any
// path. Colours and fonts come from CSS custom properties (--cpplet-*), see
// the :host rule below.

const here = (name) => new URL(name, import.meta.url).href;

const EXAMPLES = [
    ['concepts', 'Concepts and constexpr', 'Концепты и constexpr'],
    ['contracts', 'Contracts (C++26)', 'Контракты (C++26)'],
    ['errors', 'A compile error', 'Ошибка компиляции'],
    ['reflection', 'Reflection (C++26)', 'Рефлексия (C++26)'],
    ['coroutine', 'Coroutine generator', 'Генератор на корутине'],
    ['containers', 'Standard containers', 'Стандартные контейнеры'],
    ['hello', 'Hello, iostream', 'Hello, iostream'],
];

const TABS = [
    ['execute', 'Output', 'Вывод'],
    ['dump-ast', 'AST', 'AST'],
    ['dump-instantiations', 'Instantiations', 'Инстанцирования'],
    ['dump-tree-ir', 'Tree IR', 'Tree IR'],
];

const TEXT = {
    en: {
        example: 'Example', run: 'Run', stop: 'Stop', source: 'C++ source', views: 'Compiler views',
        loading: (p) => `Downloading the compiler… ${p}%`,
        starting: 'Starting the compiler…',
        ready: 'Ready. Everything runs in your browser.',
        running: (s) => `Running… ${s} s`,
        exited: (code, s) => `Exit code ${code} · ${s} s`,
        dumped: (s) => `Done in ${s} s`,
        failed: 'Compilation failed',
        stopped: 'Stopped',
        loadError: 'The compiler could not be downloaded. Check the connection and reload the page.',
        crash: (m) => `The compiler stopped unexpectedly: ${m}`,
        truncated: '\n[output is longer than the page shows]\n',
        empty: (code) => `The program printed nothing and returned ${code}.`,
        nothing: 'Nothing here for this program.',
        hidden: (n) => `${n} ${n === 1 ? 'definition' : 'definitions'} from the standard library not shown`,
        stdio: '\nThe C stdio functions (printf, puts, …) are not implemented yet. Use std::cout from <iostream>.\n',
    },
    ru: {
        example: 'Пример', run: 'Запустить', stop: 'Остановить', source: 'Код на C++', views: 'Вид результата',
        loading: (p) => `Загружаю компилятор… ${p}%`,
        starting: 'Запускаю компилятор…',
        ready: 'Готово. Всё выполняется в вашем браузере.',
        running: (s) => `Выполняется… ${s} с`,
        exited: (code, s) => `Код возврата ${code} · ${s} с`,
        dumped: (s) => `Готово за ${s} с`,
        failed: 'Ошибка компиляции',
        stopped: 'Остановлено',
        loadError: 'Не удалось загрузить компилятор. Проверьте соединение и обновите страницу.',
        crash: (m) => `Компилятор неожиданно остановился: ${m}`,
        truncated: '\n[вывод длиннее, чем показывает страница]\n',
        empty: (code) => `Программа ничего не напечатала и вернула ${code}.`,
        nothing: 'Для этой программы здесь ничего нет.',
        hidden: (n) => `Скрыто определений из стандартной библиотеки: ${n}`,
        stdio: '\nФункции C stdio (printf, puts, …) пока не реализованы. Используйте std::cout из <iostream>.\n',
    },
};

const STYLE = `
:host {
    --_bg: var(--cpplet-bg, light-dark(#ffffff, #14181d));
    --_panel: var(--cpplet-panel, light-dark(#f4f6f7, #1a2027));
    --_text: var(--cpplet-text, light-dark(#1b2229, #dfe5ea));
    --_muted: var(--cpplet-muted, light-dark(#56616c, #98a4b0));
    --_rule: var(--cpplet-rule, light-dark(#d3d9de, #2d353f));
    --_accent: var(--cpplet-accent, light-dark(#0b6b63, #5cc8bc));
    --_on-accent: var(--cpplet-on-accent, light-dark(#ffffff, #0c1a19));
    --_error: var(--cpplet-error, light-dark(#b3261e, #ff9d94));
    --_keyword: var(--cpplet-keyword, light-dark(#7a3e9d, #cfa3ec));
    --_string: var(--cpplet-string, light-dark(#8a4b08, #e8b173));
    --_comment: var(--cpplet-comment, light-dark(#66717c, #84909c));
    --_sans: var(--cpplet-font, system-ui, sans-serif);
    --_mono: var(--cpplet-mono, ui-monospace, "SF Mono", Menlo, Consolas, monospace);
    display: block; color: var(--_text); font: 15px/1.5 var(--_sans);
}
* { box-sizing: border-box; }
.frame { border: 1px solid var(--_rule); border-radius: 6px; overflow: hidden; background: var(--_bg); }
.bar { display: flex; flex-wrap: wrap; align-items: center; gap: 8px 12px; padding: 8px 12px;
       background: var(--_panel); border-bottom: 1px solid var(--_rule); }
.bar label { display: flex; align-items: center; gap: 8px; color: var(--_muted); min-width: 0; }
select, button { font: inherit; color: inherit; }
select { min-width: 0; max-width: 100%; padding: 5px 8px; border: 1px solid var(--_rule); border-radius: 4px;
         background: var(--_bg); color: var(--_text); }
.run { margin-left: auto; min-width: 7.5em; padding: 6px 16px; border: 1px solid var(--_accent); border-radius: 4px;
       background: var(--_accent); color: var(--_on-accent); font-weight: 600; cursor: pointer; }
.run:hover { filter: brightness(1.08); }
.run.stop { background: transparent; color: var(--_error); border-color: var(--_error); }
.run:disabled { opacity: .55; cursor: default; }
:focus-visible { outline: 2px solid var(--_accent); outline-offset: 2px; }
.panes { display: grid; grid-template-columns: minmax(0, 1fr) minmax(0, 1fr); height: var(--cpplet-height, 520px); }
.editor { position: relative; min-height: 0; overflow: auto; border-right: 1px solid var(--_rule); }
.sheet { position: relative; min-height: 100%; min-width: 100%; width: max-content; }
.sheet pre, textarea, .result { margin: 0; padding: 12px 16px; font: 13.5px/1.55 var(--_mono); tab-size: 4; white-space: pre; }
.sheet pre { pointer-events: none; min-height: 100%; }
textarea { position: absolute; inset: 0; width: 100%; height: 100%; border: 0; resize: none; overflow: hidden;
           background: transparent; color: transparent; caret-color: var(--_text); }
textarea:focus-visible { outline: none; }
.editor:focus-within { box-shadow: inset 0 0 0 2px var(--_accent); }
textarea::selection { background: color-mix(in srgb, var(--_accent) 28%, transparent); color: transparent; }
.k { color: var(--_keyword); } .s { color: var(--_string); } .c { color: var(--_comment); font-style: italic; }
.side { display: flex; flex-direction: column; min-height: 0; min-width: 0; }
.tabs { display: flex; overflow-x: auto; border-bottom: 1px solid var(--_rule); }
.tabs button { flex: none; padding: 8px 14px; border: 0; border-bottom: 2px solid transparent; background: none;
               color: var(--_muted); cursor: pointer; }
.tabs button:hover { color: var(--_text); }
.tabs button[aria-selected=true] { color: var(--_text); border-bottom-color: var(--_accent); }
.tabs button:focus-visible { outline-offset: -3px; }
.result { flex: 1; min-height: 0; overflow: auto; }
.result.program { white-space: pre-wrap; overflow-wrap: anywhere; }
.err { color: var(--_error); } .note { color: var(--_muted); font-family: var(--_sans); }
.status { padding: 6px 12px; border-top: 1px solid var(--_rule); background: var(--_panel); color: var(--_muted);
          font-size: 13.5px; font-variant-numeric: tabular-nums; }
@media (max-width: 760px) {
    .panes { grid-template-columns: minmax(0, 1fr); grid-template-rows: 340px 300px; height: auto; }
    .editor { border-right: 0; border-bottom: 1px solid var(--_rule); }
    .sheet pre, textarea { font-size: 16px; }
    .bar { flex-wrap: nowrap; }
    .bar label { flex: 1; }
    .bar label span { position: absolute; clip-path: inset(50%); width: 1px; height: 1px; overflow: hidden; }
    select { width: 100%; }
}
`;

const KEYWORDS = new Set(('alignas alignof asm auto bool break case catch char char8_t char16_t char32_t class co_await '
    + 'co_return co_yield concept const consteval constexpr constinit const_cast continue contract_assert decltype '
    + 'default delete do double dynamic_cast else enum explicit export extern false float for friend goto if inline int '
    + 'long mutable namespace new noexcept nullptr operator post pre private protected public register reinterpret_cast '
    + 'requires return short signed sizeof static static_assert static_cast struct switch template this thread_local '
    + 'throw true try typedef typeid typename union unsigned using virtual void volatile wchar_t while').split(' '));
const TOKEN = /(\/\/[^\n]*|\/\*[\s\S]*?(?:\*\/|$))|("(?:\\.|[^"\\\n])*"?|'(?:\\.|[^'\\\n])+'|<[\w./]+>(?=[^\S\n]*(?:\n|$))|\b\d[\w.']*)|(^[^\S\n]*#\s*\w+)|([A-Za-z_]\w*)/gm;

function highlight(source, into) {
    const nodes = [];
    let at = 0;
    for (const m of source.matchAll(TOKEN)) {
        const kind = m[1] ? 'c' : m[2] ? 's' : m[3] || KEYWORDS.has(m[4]) ? 'k' : '';
        if (!kind) continue;
        nodes.push(source.slice(at, m.index), span(kind, m[0]));
        at = m.index + m[0].length;
    }
    nodes.push(source.slice(at) + '\n');
    into.replaceChildren(...nodes);
}

function span(kind, text) {
    const el = document.createElement('span');
    el.className = kind;
    el.textContent = text;
    return el;
}

// The compiler and std/ are shipped gzipped and unpacked here, so the download
// does not depend on which MIME types the host compresses. A host that labels
// them `Content-Encoding: gzip` has already unpacked them: check the magic.
async function fetchPacked(name, onBytes) {
    const response = await fetch(here(name));
    if (!response.ok) throw new Error(`${name}: HTTP ${response.status}`);
    const chunks = [];
    for (const reader = response.body.getReader(); ;) {
        const { done, value } = await reader.read();
        if (done) break;
        chunks.push(value);
        onBytes(value.length);
    }
    const blob = new Blob(chunks);
    const magic = new Uint8Array(await blob.slice(0, 2).arrayBuffer());
    if (magic[0] !== 0x1f || magic[1] !== 0x8b) return blob.arrayBuffer();
    return new Response(blob.stream().pipeThrough(new DecompressionStream('gzip'))).arrayBuffer();
}

// Shared by every widget on the page.
let toolchain = null;
const progress = new Set();
function loadToolchain() {
    toolchain ??= (async () => {
        const sizes = await (await fetch(here('sizes.json'))).json();
        const total = sizes['cpplet.wasm.gz'] + sizes['cpplet.data.gz'];
        let got = 0;
        const onBytes = (n) => {
            got += n;
            const percent = Math.min(100, Math.round(got / total * 100));
            for (const listener of progress) listener(percent);
        };
        const [wasm, std] = await Promise.all([
            fetchPacked('cpplet.wasm.gz', onBytes), fetchPacked('cpplet.data.gz', onBytes)]);
        return { module: await WebAssembly.compile(wasm), std };
    })().catch((e) => { toolchain = null; throw e; });
    return toolchain;
}

class CppletPlayground extends HTMLElement {
    connectedCallback() {
        if (this.shadowRoot) return;
        const ru = (this.lang || document.documentElement.lang || '').toLowerCase().startsWith('ru');
        this.t = ru ? TEXT.ru : TEXT.en;
        this.label = (row) => (ru ? row[2] : row[1]);
        this.mode = 'execute';

        const root = this.attachShadow({ mode: 'open' });
        root.innerHTML = `<style>${STYLE}</style>
<div class="frame">
  <div class="bar"><label><span></span><select></select></label><button class="run" type="button"></button></div>
  <div class="panes">
    <div class="editor"><div class="sheet"><pre aria-hidden="true"></pre><textarea spellcheck="false" autocomplete="off" autocapitalize="off" autocorrect="off" wrap="off"></textarea></div></div>
    <div class="side"><div class="tabs" role="tablist"></div><pre class="result" role="tabpanel" tabindex="0"></pre></div>
  </div>
  <div class="status" role="status"></div>
</div>`;
        const $ = (selector) => root.querySelector(selector);
        this.ui = { run: $('.run'), select: $('select'), code: $('textarea'), paint: $('.sheet pre'),
                    tabs: $('.tabs'), result: $('.result'), status: $('.status') };
        const { run, select, code, tabs } = this.ui;

        $('label span').textContent = this.t.example;
        code.setAttribute('aria-label', this.t.source);
        tabs.setAttribute('aria-label', this.t.views);
        for (const row of EXAMPLES) select.add(new Option(this.label(row), row[0]));
        for (const row of TABS) {
            const tab = document.createElement('button');
            tab.type = 'button';
            tab.role = 'tab';
            tab.dataset.mode = row[0];
            tab.textContent = this.label(row);
            tabs.append(tab);
        }
        this.selectTab('execute');
        this.setRunning(false);
        run.disabled = true;

        run.addEventListener('click', () => (this.worker ? this.stop() : this.start()));
        select.addEventListener('change', () => this.openExample(select.value));
        code.addEventListener('input', () => highlight(code.value, this.ui.paint));
        code.addEventListener('keydown', (e) => this.onKey(e));
        tabs.addEventListener('click', (e) => this.pickTab(e.target.closest('button')));
        tabs.addEventListener('keydown', (e) => {
            const step = { ArrowRight: 1, ArrowLeft: -1 }[e.key];
            if (!step) return;
            const all = [...tabs.children];
            const next = all[(all.indexOf(root.activeElement) + step + all.length) % all.length];
            next.focus();
            this.pickTab(next);
        });
        this.boot();
    }

    disconnectedCallback() { this.stop(); }

    async boot() {
        const onProgress = (p) => this.say(p < 100 ? this.t.loading(p) : this.t.starting);
        progress.add(onProgress);
        onProgress(0);
        const first = this.openExample(this.getAttribute('example') || EXAMPLES[0][0]);
        try {
            this.toolchain = await loadToolchain();
            await first;
        } catch (e) {
            console.error(e);
            return this.say(this.t.loadError, true);
        } finally {
            progress.delete(onProgress);
        }
        this.ui.run.disabled = false;
        this.say(this.t.ready);
    }

    async openExample(name) {
        this.stop();
        this.ui.select.value = name;
        const response = await fetch(here(`examples/${name}.cpp`));
        if (!response.ok) throw new Error(`examples/${name}.cpp: HTTP ${response.status}`);
        const source = await response.text();
        if (this.ui.select.value !== name) return;
        this.ui.code.value = source;
        highlight(source, this.ui.paint);
        this.ui.result.replaceChildren();
        if (this.toolchain) this.say(this.t.ready);
    }

    onKey(e) {
        const { code } = this.ui;
        if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) {
            e.preventDefault();
            if (!this.ui.run.disabled) this.start();
        } else if (e.key === 'Escape') {
            this.tabLeaves = true;         // Esc, then Tab moves the focus on
            return;
        } else if (e.key === 'Tab' && !e.shiftKey && !this.tabLeaves) {
            e.preventDefault();
            // execCommand is what keeps the native undo stack intact.
            document.execCommand('insertText', false, '    ');
        } else if (e.key === 'Enter' && !e.isComposing) {
            e.preventDefault();
            const before = code.value.slice(0, code.selectionStart);
            const indent = /[^\n]*$/.exec(before)[0].match(/^\s*/)[0] + (/\{\s*$/.test(before) ? '    ' : '');
            document.execCommand('insertText', false, '\n' + indent);
        }
        this.tabLeaves = false;
    }

    selectTab(mode) {
        this.mode = mode;
        for (const tab of this.ui.tabs.children) {
            const on = tab.dataset.mode === mode;
            tab.setAttribute('aria-selected', on);
            tab.tabIndex = on ? 0 : -1;
        }
        this.ui.result.classList.toggle('program', mode === 'execute');
    }

    pickTab(tab) {
        if (!tab || tab.dataset.mode === this.mode) return;
        this.selectTab(tab.dataset.mode);
        this.ui.result.replaceChildren();
        if (!this.ui.run.disabled) this.start();
    }

    start() {
        this.stop();
        const { result, code } = this.ui;
        const mode = this.mode;
        result.replaceChildren();
        this.setRunning(true);
        const began = performance.now();
        const seconds = () => ((performance.now() - began) / 1000).toFixed(1);
        this.say(this.t.running('0.0'));
        this.clock = setInterval(() => this.say(this.t.running(seconds())), 100);

        let printed = '', errors = '', hidden = 0;
        const worker = this.worker = new Worker(here('worker.js'));
        const crash = (message) => {
            this.finish();
            this.print('err', this.t.crash(message));
            this.say(this.t.failed, true);
        };
        worker.onerror = (e) => { e.preventDefault(); crash(e.message); };
        worker.onmessage = ({ data: m }) => {
            if (this.worker !== worker) return;
            if (m.type === 'output') {
                this.print(m.stream, m.text);
                if (m.stream === 'out') printed += m.text; else errors += m.text;
            } else if (m.type === 'truncated') {
                this.print('note', this.t.truncated);
            } else if (m.type === 'hidden') {
                hidden = m.count;
            } else if (m.type === 'crash') {
                crash(m.message);
            } else if (m.type === 'done') {
                const time = (m.ms / 1000).toFixed(m.ms < 100 ? 3 : 1);
                this.finish();
                if (/call target unresolved: \w*(printf|puts|putchar|scanf)\b/.test(errors)) this.print('note', this.t.stdio);
                if (!printed && !errors) this.print('note', mode === 'execute' ? this.t.empty(m.code) : this.t.nothing);
                const rejected = /: (fatal )?error: /.test(errors);
                const text = rejected ? this.t.failed : mode === 'execute' ? this.t.exited(m.code, time) : this.t.dumped(time);
                this.say(hidden ? `${text} · ${this.t.hidden(hidden)}` : text, rejected);
            }
        };
        worker.postMessage({ ...this.toolchain, source: code.value, mode });
    }

    stop() {
        if (!this.worker) return;
        this.finish();
        this.say(this.t.stopped);
    }

    finish() {
        this.worker.terminate();
        this.worker = null;
        clearInterval(this.clock);
        this.setRunning(false);
    }

    setRunning(on) {
        this.ui.run.textContent = on ? this.t.stop : this.t.run;
        this.ui.run.classList.toggle('stop', on);
    }

    print(kind, text) {
        this.ui.result.append(kind === 'out' ? text : span(kind, text));
    }

    say(text, isError = false) {
        this.ui.status.textContent = text;
        this.ui.status.classList.toggle('err', isError);
    }
}

customElements.define('cpplet-playground', CppletPlayground);
