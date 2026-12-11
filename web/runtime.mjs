import releases from '../pgwhatif/versions.json' with { type: 'json' };

const supportedMajors = Object.keys(releases).map(release => Number(release.split('.')[0]));

async function getResource(url) {
  const response = await fetch(url);
  if (!response.ok) throw new Error(`Unable to load ${url.pathname} (HTTP ${response.status})`);
  return response;
}

export async function loadPlanner(version, base = new URL('./', import.meta.url), read = getResource) {
  if (!supportedMajors.includes(version)) throw new Error('Unsupported PostgreSQL major');
  const folder = new URL(version + '/', base);
  const [module, binary] = await Promise.all([
    import(new URL('engine.mjs', folder).href),
    read(new URL('engine.wasm', folder)).then(response => response.arrayBuffer()),
  ]);
  const pg = await module.default({ wasmBinary: binary });
  if (pg._pgwhatif_abi_version() !== 3) throw new Error('Incompatible planner ABI');
  return {
    request(request) {
      const input = pg.stringToNewUTF8(JSON.stringify(request, (key, value) => {
        if (typeof value === "number" && !Number.isFinite(value)) throw new Error(`Non-finite number in planner input: ${key}`);
        return value;
      }));
      let output;
      try {
        output = pg.ccall('pgwhatif_request', 'pointer', ['pointer'], [input]);
        if (!output) throw new Error('Unable to allocate the planner response');
        const result = JSON.parse(pg.UTF8ToString(output));
        if (result.error) throw new Error(result.error);
        return result;
      } finally {
        if (output) pg.ccall('pgwhatif_free', null, ['pointer'], [output]);
        pg.ccall('free', null, ['pointer'], [input]);
      }
    },
  };
}
