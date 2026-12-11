// Replay the native differential fixtures in one WebAssembly engine per major.
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { text } from 'node:stream/consumers';
import { isDeepStrictEqual } from 'node:util';
import { pathToFileURL } from 'node:url';

const [, , directory, major] = process.argv;
const base = pathToFileURL(resolve(directory) + '/');
const { loadPlanner } = await import(new URL('runtime.mjs', base));
const engine = await loadPlanner(Number(major), base, async url => new Response(await readFile(url)));

const cases = JSON.parse(await text(process.stdin));
for (const [index, { request, result, error }] of cases.entries()) {
  const expected = error === undefined ? result : { error };
  let actual;
  try {
    actual = engine.request(request);
  } catch (e) {
    actual = { error: e.message };
  }
  // Keep both sides in JavaScript's JSON number representation. Let pytest
  // decide whether a difference is significant using the stock-plan comparator.
  if (!isDeepStrictEqual(actual, expected)) {
    console.log(JSON.stringify({ index, actual, expected }));
  }
}

assert.throws(() => engine.request({ sql: 'SELECT * FROM orders' }), /does not exist/);
assert.equal(engine.request({ sql: 'SELECT 1' }).explain[0].Plan['Node Type'], 'Result');
