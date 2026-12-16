#!/usr/bin/env node
// ESB64 fuzz harness: bundles tests/fuzz-entry.ts to ESM, provisions the seed
// args, runs the differential fuzz vs Node natives, propagates divergences as
// a nonzero exit. Usage: node tests/fuzz.mjs [iterations] [seed]
import {runBundledTest} from '../tooling/test-bundle.mjs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

var ROOT = dirname(fileURLToPath(import.meta.url));
var ENTRY = join(ROOT, 'fuzz-entry.ts');
var BUNDLE = join(ROOT, '.esb64-fuzz.bundle.mjs');

const iterations=Number(process.argv[2]??'5000'),seed=Number(process.argv[3]??'42');
if(process.argv.length>4||!Number.isSafeInteger(iterations)||iterations<1||iterations>1000000||!Number.isSafeInteger(seed)||seed<0||seed>0xffffffff||process.argv[3]==='')throw Error('Invalid ESB64 fuzz controls');
globalThis.ESB64_FUZZ_ARGS=[String(iterations),String(seed)];

await runBundledTest(ENTRY,BUNDLE);
