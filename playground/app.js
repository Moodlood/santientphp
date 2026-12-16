import { PLAYGROUND_PRESETS } from './examples.js';

const worker = new Worker(new URL('./worker.js', import.meta.url), { type: 'module' });
let nextReqId = 1;
const pending = new Map();

function callWorker(type, payload) {
  return new Promise((resolve, reject) => {
    const id = nextReqId++;
    pending.set(id, { resolve, reject });
    worker.postMessage({ id, type, payload });
  });
}

worker.addEventListener('message', (event) => {
  const { id, ok, error, ...rest } = event.data || {};
  const entry = pending.get(id);
  if (!entry) return;
  pending.delete(id);
  if (ok) entry.resolve(rest);
  else entry.reject(new Error(error || 'Worker failure'));
});

const el = {
  status: document.getElementById('wasm-status'),
  presetSelect: document.getElementById('preset-select'),
  presetDesc: document.getElementById('preset-description'),
  optSelect: document.getElementById('opt-select'),
  targetSelect: document.getElementById('target-select'),
  dynamicToggle: document.getElementById('dynamic-toggle'),
  editor: document.getElementById('code-editor'),
  lineNumbers: document.getElementById('line-numbers'),
  btnRun: document.getElementById('btn-run'),
  btnFormat: document.getElementById('btn-format'),
  btnShare: document.getElementById('btn-share'),
  runMetrics: document.getElementById('run-metrics'),
  execNote: document.getElementById('exec-note'),
  stdoutOutput: document.getElementById('stdout-output'),
  asmOutput: document.getElementById('asm-output'),
  llvmOutput: document.getElementById('llvm-output'),
  irOutput: document.getElementById('ir-output'),
  astOutput: document.getElementById('ast-output'),
  diagCount: document.getElementById('diag-count'),
  diagList: document.getElementById('diag-list'),
  tabs: Array.from(document.querySelectorAll('[role="tab"]')),
  panels: Array.from(document.querySelectorAll('[role="tabpanel"]'))
};

function updateLineNumbers() {
  const lineCount = Math.max(1, el.editor.value.split('\n').length);
  const lines = [];
  for (let i = 1; i <= lineCount; i++) lines.push(String(i));
  el.lineNumbers.textContent = lines.join('\n');
}

function selectTab(tab) {
  for (const t of el.tabs) {
    const active = t === tab;
    t.setAttribute('aria-selected', active ? 'true' : 'false');
    t.tabIndex = active ? 0 : -1;
  }
  const targetId = tab.dataset.panel;
  for (const p of el.panels) {
    const active = p.id === targetId;
    p.hidden = !active;
    if (active) p.tabIndex = 0;
    else p.removeAttribute('tabindex');
  }
}

el.tabs.forEach((tab, index) => {
  tab.addEventListener('click', () => selectTab(tab));
  tab.addEventListener('keydown', (event) => {
    let nextIdx = -1;
    if (event.key === 'ArrowRight') nextIdx = (index + 1) % el.tabs.length;
    else if (event.key === 'ArrowLeft') nextIdx = (index - 1 + el.tabs.length) % el.tabs.length;
    else if (event.key === 'Home') nextIdx = 0;
    else if (event.key === 'End') nextIdx = el.tabs.length - 1;
    if (nextIdx >= 0) {
      event.preventDefault();
      el.tabs[nextIdx].focus();
      selectTab(el.tabs[nextIdx]);
    }
  });
});

function populatePresets() {
  for (const preset of PLAYGROUND_PRESETS) {
    const opt = document.createElement('option');
    opt.value = preset.id;
    opt.textContent = preset.label;
    el.presetSelect.appendChild(opt);
  }
}

function applyPreset(presetId) {
  const preset = PLAYGROUND_PRESETS.find((p) => p.id === presetId) || PLAYGROUND_PRESETS[0];
  el.presetSelect.value = preset.id;
  el.presetDesc.textContent = preset.description;
  el.optSelect.value = String(preset.optLevel);
  el.targetSelect.value = preset.target;
  el.dynamicToggle.checked = Boolean(preset.dynamicMode);
  el.editor.value = preset.code;
  updateLineNumbers();
}

function encodeShareState() {
  const payload = {
    s: el.editor.value,
    o: Number(el.optSelect.value),
    t: el.targetSelect.value,
    d: el.dynamicToggle.checked ? 1 : 0
  };
  const bytes = new TextEncoder().encode(JSON.stringify(payload));
  let bin = '';
  for (const b of bytes) bin += String.fromCharCode(b);
  return '#code=' + btoa(bin);
}

function tryLoadFromHash() {
  if (!window.location.hash.startsWith('#code=')) return false;
  try {
    const b64 = window.location.hash.slice('#code='.length);
    const bin = atob(b64);
    const bytes = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
    const data = JSON.parse(new TextDecoder().decode(bytes));
    if (typeof data.s === 'string') {
      el.editor.value = data.s;
      el.optSelect.value = String(data.o ?? 2);
      el.targetSelect.value = data.t || 'x86_64-linux';
      el.dynamicToggle.checked = Boolean(data.d);
      el.presetDesc.textContent = 'Loaded from shared permalink';
      updateLineNumbers();
      return true;
    }
  } catch {
    return false;
  }
  return false;
}

function addChip(text, tone) {
  const span = document.createElement('span');
  span.className = 'metric-chip';
  if (tone) span.dataset.tone = tone;
  span.textContent = text;
  el.runMetrics.appendChild(span);
}

function renderResult(res) {
  el.runMetrics.textContent = '';
  el.diagList.textContent = '';

  const diags = Array.isArray(res.diagnostics) ? res.diagnostics : [];
  el.diagCount.textContent = String(diags.length);

  if (diags.length === 0) {
    const okLi = document.createElement('li');
    okLi.className = 'diag-item';
    okLi.textContent = 'No compiler errors or warnings.';
    el.diagList.appendChild(okLi);
  } else {
    for (const d of diags) {
      const li = document.createElement('li');
      li.className = 'diag-item';
      li.dataset.severity = d.severity || 'error';
      li.textContent = d.formatted || `line ${d.line}:${d.column}: ${d.message}`;
      el.diagList.appendChild(li);
    }
  }

  addChip(res.compiled ? 'Compile: OK' : 'Compile: Failed', res.compiled ? 'ok' : 'err');
  if (typeof res.compileMs === 'number') {
    addChip(`Compile: ${res.compileMs.toFixed(1)} ms`);
  }
  if (res.compiled) {
    if (res.executed) {
      addChip(`Exit: ${res.exitCode}`, res.exitCode === 0 ? 'ok' : 'warn');
      addChip(`IR Steps: ${res.stepsExecuted}`);
      if (typeof res.execMs === 'number') {
        addChip(`Exec: ${res.execMs.toFixed(1)} ms`);
      }
    } else if (res.nativeOnly) {
      addChip('Sandbox: Native-Only OS FFI', 'warn');
    } else if (res.timedOut) {
      addChip('Sandbox: Step Limit Reached', 'warn');
    }
  }

  if (res.executionNote) {
    el.execNote.hidden = false;
    el.execNote.textContent = res.executionNote;
  } else {
    el.execNote.hidden = true;
    el.execNote.textContent = '';
  }

  if (!res.compiled && diags.length > 0) {
    el.stdoutOutput.textContent = diags.map((d) => d.formatted || d.message).join('\n\n');
  } else {
    el.stdoutOutput.textContent = res.stdout || (res.executed ? '(program exited with no stdout)' : '(no runtime stdout)');
  }

  el.asmOutput.textContent = res.x86Asm || '// Fix compilation errors to inspect x86_64 assembly.';
  el.llvmOutput.textContent = res.llvmIr || '; Fix compilation errors to inspect LLVM IR.';
  el.irOutput.textContent = res.sphirAfter || res.sphirBefore || '; Fix compilation errors to inspect SPHIR.';
  el.astOutput.textContent = res.ast || '// Fix syntax errors to inspect AST.';
}

async function runEvaluate(formatOnly = false) {
  el.btnRun.disabled = true;
  el.btnFormat.disabled = true;
  try {
    const { result } = await callWorker('evaluate', {
      source: el.editor.value,
      filename: 'playground.sph',
      optLevel: Number(el.optSelect.value),
      target: el.targetSelect.value,
      dynamicMode: el.dynamicToggle.checked,
      run: !formatOnly,
      formatOnly
    });
    if (formatOnly) {
      if (result.compiled && typeof result.formattedCode === 'string') {
        el.editor.value = result.formattedCode;
        updateLineNumbers();
      }
    } else {
      renderResult(result);
    }
  } catch (err) {
    el.execNote.hidden = false;
    el.execNote.textContent = `Playground worker error: ${err.message}`;
  } finally {
    el.btnRun.disabled = false;
    el.btnFormat.disabled = false;
  }
}

el.editor.addEventListener('input', updateLineNumbers);
el.editor.addEventListener('scroll', () => {
  el.lineNumbers.scrollTop = el.editor.scrollTop;
});
el.editor.addEventListener('keydown', (event) => {
  if ((event.ctrlKey || event.metaKey) && event.key === 'Enter') {
    event.preventDefault();
    if (!el.btnRun.disabled) runEvaluate(false);
  } else if (event.key === 'Tab') {
    event.preventDefault();
    const start = el.editor.selectionStart;
    const end = el.editor.selectionEnd;
    el.editor.setRangeText('    ', start, end, 'end');
    updateLineNumbers();
  }
});

el.presetSelect.addEventListener('change', () => {
  applyPreset(el.presetSelect.value);
  if (!el.btnRun.disabled) runEvaluate(false);
});
el.optSelect.addEventListener('change', () => {
  if (!el.btnRun.disabled) runEvaluate(false);
});
el.targetSelect.addEventListener('change', () => {
  if (!el.btnRun.disabled) runEvaluate(false);
});
el.dynamicToggle.addEventListener('change', () => {
  if (!el.btnRun.disabled) runEvaluate(false);
});
el.btnRun.addEventListener('click', () => runEvaluate(false));
el.btnFormat.addEventListener('click', () => runEvaluate(true));
el.btnShare.addEventListener('click', async () => {
  const hash = encodeShareState();
  history.replaceState(null, '', hash);
  try {
    await navigator.clipboard.writeText(window.location.href);
    el.btnShare.textContent = 'Copied URL!';
    setTimeout(() => { el.btnShare.textContent = 'Share Link'; }, 1600);
  } catch {
    el.btnShare.textContent = 'URL Updated';
    setTimeout(() => { el.btnShare.textContent = 'Share Link'; }, 1600);
  }
});

populatePresets();
if (!tryLoadFromHash()) {
  applyPreset('hello');
}

callWorker('init', {})
  .then(({ version }) => {
    el.status.textContent = `sphc ${version} (WASM ready)`;
    el.status.dataset.state = 'ready';
    el.btnRun.disabled = false;
    return runEvaluate(false);
  })
  .catch((err) => {
    el.status.textContent = 'WASM bundle not built locally';
    el.status.dataset.state = 'error';
    el.execNote.hidden = false;
    el.execNote.textContent =
      `Could not load playground/wasm/sphc_wasm.js (${err.message}). ` +
      `Build with Emscripten (emcmake cmake -B build-wasm && cmake --build build-wasm --target sphc_wasm) or visit the deployed GitHub Pages site.`;
  });

