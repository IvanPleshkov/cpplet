# cpplet playground

cpplet compiled to WebAssembly, with a small page around it. Everything runs in
the visitor's browser; there is no server side.

```
web/build.sh          # needs em++ (Emscripten) on PATH; writes build-web/dist/
python3 -m http.server -d build-web/dist 8000
```

`build-web/dist/` is a static site of about 2 MB. All its URLs are relative and
it needs no special headers, so it can be copied under any path of any host.
`.github/workflows/pages.yml` publishes it to GitHub Pages on every push to
`main` that touches the compiler, `std/` or `web/`.

## Embedding

`index.html` is only a frame around a custom element. To put the playground in
another page, copy the folder and load the script from it:

```html
<script type="module" src="/cpplet/playground.js"></script>
<cpplet-playground lang="ru" example="contracts"></cpplet-playground>
```

`lang` is `en` or `ru` and defaults to the language of the page; `example` names
a file in `examples/`. The element follows the page's `color-scheme`; a page
with its own theme switch should set `color-scheme` on the element. Override its
look with CSS custom properties: `--cpplet-bg`, `--cpplet-panel`,
`--cpplet-text`, `--cpplet-muted`, `--cpplet-rule`, `--cpplet-accent`,
`--cpplet-on-accent`, `--cpplet-error`, `--cpplet-keyword`, `--cpplet-string`,
`--cpplet-comment`, `--cpplet-font`, `--cpplet-mono`, `--cpplet-height`.

## Running the tests through WebAssembly

`web/build.sh node` writes `build-web/cpplet-wasm`, a drop-in `cpplet` that runs
the WebAssembly build under Node:

```
CPPLET=$PWD/build-web/cpplet-wasm tests/run-one.sh <name>
```
