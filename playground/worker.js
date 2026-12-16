let modulePromise = null;

async function getCompiler() {
  if (!modulePromise) {
    modulePromise = import('./wasm/sphc_wasm.js').then((mod) => mod.default());
  }
  return modulePromise;
}

self.addEventListener('message', async (event) => {
  const { id, type, payload } = event.data || {};
  try {
    const wasm = await getCompiler();
    if (type === 'init') {
      const verPtr = wasm._sph_playground_version();
      const version = wasm.UTF8ToString(verPtr);
      self.postMessage({ id, ok: true, version });
      return;
    }

    if (type === 'evaluate') {
      const jsonStr = JSON.stringify(payload);
      const inPtr = wasm.stringToNewUTF8(jsonStr);
      let outJson = '';
      try {
        const outPtr = wasm._sph_playground_run(inPtr);
        outJson = wasm.UTF8ToString(outPtr);
      } finally {
        wasm._free(inPtr);
      }
      self.postMessage({ id, ok: true, result: JSON.parse(outJson) });
    }
  } catch (err) {
    self.postMessage({
      id,
      ok: false,
      error: err instanceof Error ? err.message : String(err)
    });
  }
});

