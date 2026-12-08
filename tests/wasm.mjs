// Replay the native differential fixtures in one WebAssembly engine per major.
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { text } from 'node:stream/consumers';
import { pathToFileURL } from 'node:url';

const [, , directory, major] = process.argv;
const base = pathToFileURL(resolve(directory) + '/');
const { loadPlanner } = await import(new URL('runtime.mjs', base));
const engine = await loadPlanner(Number(major), base, async url => new Response(await readFile(url)));

for (const { request, result, error: expectedError } of JSON.parse(await text(process.stdin))) {
  try {
    if (expectedError !== undefined) {
      assert.throws(() => engine.request(request), { message: expectedError });
    } else {
      assert.deepEqual(engine.request(request), result);
    }
  } catch (error) {
    const input = request.sql || request.describe_index || 'imported EXPLAIN';
    console.error(`PostgreSQL ${major} failed to match native output for`, input);
    throw error;
  }
}

assert.throws(() => engine.request({ sql: 'SELECT * FROM orders' }), /does not exist/);
assert.equal(engine.request({ sql: 'SELECT 1' }).explain[0].Plan['Node Type'], 'Result');
