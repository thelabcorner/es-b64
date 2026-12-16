#!/usr/bin/env node
// ESB64 test harness: bundles tests/esb64-test-entry.ts to ESM, runs it in
// Node, and propagates failures as a nonzero exit. Node's native atob/btoa,
// Buffer and TextDecoder are the differential oracles.
import {runBundledTest} from '../tooling/test-bundle.mjs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

var ROOT = dirname(fileURLToPath(import.meta.url));
var ENTRY = join(ROOT, 'esb64-test-entry.ts');
var BUNDLE = join(ROOT, '.esb64-test.bundle.mjs');

await runBundledTest(ENTRY,BUNDLE);
