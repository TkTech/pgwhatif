import { loadPlanner } from './runtime.mjs';
let current;
let engine;
self.onmessage = async ({ data: { id, version, request } }) => {
  try {
    if (current !== version || !engine) {
      current = version;
      const loading = loadPlanner(version);
      engine = loading;
      loading.catch(() => { if (engine === loading) engine = undefined; });
    }
    const result = (await engine).request(request);
    self.postMessage({ id, result });
  } catch (error) {
    self.postMessage({ id, error: String(error.message ?? error) });
  }
};
