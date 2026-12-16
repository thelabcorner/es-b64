#!/usr/bin/env node
// ESB64 build: bundles the TypeScript core into
//   dist/ESB64.jsx                - bannerless IIFE (COM-eval / $.evalFile safe),
//                                   defines var ESB64 (the facade)
//   dist/vendor-esb64.js          - production drop-in: facade + install footer
//                                   that fills the global atob/btoa gap when
//                                   absent (true polyfill semantics)
//   dist/vendor-esb64-runtime.js  - slim atob/btoa-only vendor (per-eval
//                                   injection), same gap-fill footer
//   dist/ESB64-runtime.jsx        - build intermediate (bare bundle, no shim,
//                                   no footer - not standalone-loadable)
//   dist/esb64-core.esm.mjs       - ESM bundle of the core for Node harnesses
import { execFileSync } from 'node:child_process';
import { mkdirSync, readFileSync, writeFileSync, rmSync } from 'node:fs';
import { buildSync } from 'esbuild';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import {resolveTools,runEstc,compositionApis,resolveNative,nativeReceipt,validateClosure,resolvePython,minifierEnv,sha256} from './tooling/toolchain.mjs';

var ROOT = dirname(fileURLToPath(import.meta.url));
var DIST = join(ROOT, 'dist');
var ENTRY = join(ROOT, 'src', 'index.ts');
var WANT_ACCEL=process.argv.includes('--accel');
var RELEASED_NATIVE=process.argv.includes('--released-native');
if(RELEASED_NATIVE&&!WANT_ACCEL)throw Error('--released-native requires --accel');
var tools=resolveTools({composition:WANT_ACCEL});
var apis,native,python;
if(WANT_ACCEL){
  if(Object.hasOwn(process.env,'ESB64_RUNTIME_PATH')||Object.hasOwn(process.env,'ESB64_ACCEL_PATH'))throw Error('ESB64: owner build requires its own generated runtime and selected native input lane');
  apis=await compositionApis(tools);
  native=await resolveNative({released:RELEASED_NATIVE,validateManifest:apis.buildApi.validateManifest});
  python=resolvePython();
  console.log('[esb64-build] native '+native.source+' sha256:'+native.sha256);
}

function esmBuild(entry, outfile) {
  buildSync({entryPoints:[entry],outfile,bundle:true,format:'esm',platform:'node',target:'es2019',logLevel:'warning'});
}

function estcBuild(config) {
  runEstc(['build','--config',config],{tools});
}

mkdirSync(DIST, { recursive: true });
rmSync(join(DIST,'ESB64.build-inputs.json'),{force:true});

// 1. ESM core bundle (Node harnesses import this).
esmBuild(ENTRY, join(DIST, 'esb64-core.esm.mjs'));

// 2. Canonical ExtendScript facade. ESTC owns ES3 normalization and keeps
// esbuild's helper compatibility bundle-local instead of mutating host globals.
var jsx = join(DIST, 'ESB64.jsx');
estcBuild('./extendscript.estc.config.mjs');

// 2b. Accelerated self-extracting single-file bundle (ESB64.accel.jsx).
// Requires the selected native input lane and installed ESPACK.
// Composition: espack bundle (defines ESPAK with the
// inlined atob lane + the embedded DLL) + this facade (defines ESB64) + the
// accelerator adapter (ESPAK.attach: ES3-first, native swap on success).
// Explicit accelerator builds fail when any required input is absent.
var ACCELERATOR = [
  '',
  '(function () {',
  '  // ESB64 accelerator adapter (ESPAK capability switch) - ES3 first, native',
  '  // swap on success. Parity contract: the native lane must produce',
  '  // byte-identical results to the ES3 lane for every input dispatched',
  '  // here; esb64\'s differential corpus runs in both modes (live-verify).',
  '  if (typeof ESPAK !== "object" || !ESPAK || typeof ESPAK.attach !== "function") return;',
  '  var origAtob = ESB64.atob;',
  '  var origBtoa = ESB64.btoa;',
  '  var origInstall = ESB64.install;',
  '  var facade = ESB64;',
  '  var SURROGATE_RE = /[\\uD800-\\uDFFF]/;',
  '  var NON_LATIN1_RE = /[^\\x00-\\xff]/;',
  '  var NON_ASCII_RE = /[^\\x01-\\x7f]/;',
  '  function invalidCharacter(msg) {',
  '    var e = new Error(msg);',
  '    try { e.name = "InvalidCharacterError"; } catch (ignore) {}',
  '    return e;',
  '  }',
  '  // Lane C (merge architecture v1): attach by NAME, never index 0 - the',
  '  // merged bundle carries multiple payloads and index 0 is not ESB64Native.',
  '  var accel = ESPAK.attach({',
  '    es3: null,',
  '    buildNative: function (lib) {',
  '      return {',
  '        atob: function (text) {',
  '          var raw = String(text);',
  '          // NUL/non-ASCII cannot cross the string boundary reliably:',
  '          // keep the WHATWG-exact ES3 lane for them.',
  '          if (NON_ASCII_RE.test(raw)) return origAtob(raw);',
  '          var out;',
  '          try { out = lib.b64decode(raw); }',
  '          catch (e) {',
  '            if (typeof e.number === "number" && e.number === 10001) {',
  '              throw invalidCharacter("atob: the string to be decoded is not correctly encoded");',
  '            }',
  '            // Any other POSITIVE native error (e.g. 10004 allocator',
  '            // exhaustion) is a transient lane failure: fall back to the ES3',
  '            // lane for this call. Negative codes are fatal, never returned.',
  '            if (typeof e.number === "number" && e.number > 0) return origAtob(raw);',
  '            throw e;',
  '          }',
  '          if (typeof out !== "string") return origAtob(raw);',
  '          return out;',
  '        },',
  '        btoa: function (text) {',
  '          var raw = String(text);',
  '          if (raw.indexOf("\\0") >= 0 || NON_LATIN1_RE.test(raw)) return origBtoa(raw);',
  '          var out;',
  '          try { out = lib.b64encode(raw); }',
  '          catch (e) {',
  '            if (typeof e.number === "number" && e.number === 10002) {',
  '              throw invalidCharacter("btoa: the string to be encoded contains characters outside of the Latin1 range");',
  '            }',
  '            // Any other POSITIVE native error (e.g. 10004 allocator',
  '            // exhaustion) is a transient lane failure: fall back to the ES3',
  '            // lane for this call. Negative codes are fatal, never returned.',
  '            if (typeof e.number === "number" && e.number > 0) return origBtoa(raw);',
  '            throw e;',
  '          }',
  '          if (typeof out !== "string") return origBtoa(raw);',
  '          return out;',
  '        }',
  '      };',
  '    },',
  '    onMode: function (mode, lib, impl) {',
  '      if (mode === "native") {',
  '        ESB64.atob = impl.atob;',
  '        ESB64.btoa = impl.btoa;',
  '        ESB64.encodeLatin1 = impl.btoa;',
  '        ESB64.decodeLatin1 = impl.atob;',
  '        ESB64.encodeUtf8 = function (text) {',
  '          var raw = String(text), out;',
  '          if (typeof lib.b64encodeUtf8 === "function" && raw.indexOf("\\0") < 0 && !SURROGATE_RE.test(raw)) {',
  '            try { out = lib.b64encodeUtf8(raw); } catch (e) { if (!(typeof e.number === "number" && e.number > 0)) throw e; }',
  '            if (typeof out === "string") return out;',
  '          }',
  '          return impl.btoa(facade.utf8Encode(raw));',
  '        };',
  '        ESB64.decodeUtf8 = function (text) {',
  '          var raw = String(text), out;',
  '          if (typeof lib.b64decodeUtf8 === "function" && !NON_ASCII_RE.test(raw)) {',
  '            try { out = lib.b64decodeUtf8(raw); } catch (e) {',
  '              if (e.number === 10001) throw invalidCharacter("atob: the string to be decoded is not correctly encoded");',
  '              if (!(typeof e.number === "number" && e.number > 0)) throw e;',
  '            }',
  '            if (typeof out === "string") return out;',
  '          }',
  '          return facade.utf8Decode(impl.atob(raw));',
  '        };',
  '        var g = null;',
  '        try { if (typeof $ !== "undefined" && $.global) { g = $.global; } } catch (e1) {}',
  '        if (g) {',
  '          if (g.atob === origAtob || g.atob === ESB64.atobLane) g.atob = impl.atob;',
  '          if (g.btoa === origBtoa || g.btoa === ESB64.btoaLane) g.btoa = impl.btoa;',
  '          ESB64.install = function (options) {',
  '            origInstall(options);',
  '            if (g.atob === facade.atobLane || g.atob === origAtob) g.atob = impl.atob;',
  '            if (g.btoa === facade.btoaLane || g.btoa === origBtoa) g.btoa = impl.btoa;',
  '            return facade.capabilities();',
  '          };',
  '        }',
  '      }',
  '    }',
  '  }, "ESB64Native");',
  '  if (accel && accel.mode) ESB64.acceleration = accel.mode;',
  '  var g = null;',
  '  try { if (typeof $ !== "undefined" && $.global) { g = $.global; } } catch (e1) {}',
  '  if (g) { g.ESB64 = ESB64; g.ESPAK = ESPAK; }',
  '}());',
  ''
].join('\n');

function gitHead() {
  try {
    const git=(...args)=>execFileSync('git',args,{cwd:ROOT,encoding:'utf8'}).trim();
    const norm=p=>{const n=p.replace(/\\/g,'/').replace(/\/$/,'');return process.platform==='win32'?n.toLowerCase():n;};
    if(norm(git('rev-parse','--show-toplevel'))!==norm(ROOT)||git('status','--porcelain','--untracked-files=normal'))return undefined;
    const head=git('rev-parse','HEAD');return /^[a-f0-9]{40}$/.test(head)?head:undefined;
  } catch (ignore) {return undefined;}
}

async function buildAccel() {
  const runtimePath=join(DIST,'vendor-esb64-runtime.js');
  var facadeText = readFileSync(join(DIST, 'ESB64.jsx'), 'utf8');
  // Lane C (merge architecture): emit the manifest sidecar (pinned schema
  // contract/manifest-schema-v1) + the loader-free facade artifact for the
  // composer. Accel-only: no payloads, the shared ESB64Native accelerator is
  // the single "1" that every merged bundle shares.
  var facadeOut = facadeText + '\n' + ACCELERATOR +
    '// ESB64.facade.jsx - loader-free facade + espack adapter (composer appends to a merged bundle; requires ESPAK on $.global)\n';
  writeFileSync(join(DIST, 'ESB64.facade.jsx'), facadeOut);
  var packageInfo = JSON.parse(readFileSync(join(ROOT, 'package.json'), 'utf8'));
  var {buildApi:espackBuildApi,libraries:espackLibraries}=apis;
  var dllBytes=native.bytes;
  var accelVersion=native.source==='locked-release'?'2':'3';
  var accel={name:'ESB64Native',version:accelVersion,len:dllBytes.length,b64:dllBytes.toString('base64'),fileName:'ESB64Native_v'+accelVersion+'.dll',dir:''};
  // One selected byte snapshot feeds both rendered loader and manifest.
  // The owner-generated runtime is explicit, never ESPACK's bootstrap.
  var bundleText=espackBuildApi.renderBundle({bundleName:'esb64',cacheDir:'',payloads:[],accel,runtimePath,deferB64:false});
  var library = espackLibraries.libraryFromFile({
    id: 'esb64',
    version: packageInfo.version,
    global: 'ESB64',
    path: join(DIST, 'ESB64.facade.jsx'),
    contract: [
      { name: 'atob', type: 'function' },
      { name: 'btoa', type: 'function' },
      { name: 'utf8Decode', type: 'function' },
      { name: 'utf8Encode', type: 'function' }
    ],
    provenance: {
      package: packageInfo.name,
      repository: packageInfo.repository && packageInfo.repository.url,
      commit: gitHead(),
      artifact: 'dist/ESB64.facade.jsx'
    }
  });
  var accelManifest = espackBuildApi.makeManifest({
    bundleName: 'esb64',
    cacheDir: '',
    accel: accel,
    payloads: [],
    libraries: [library],
    entries: [{ id: 'esb64', range: '=' + packageInfo.version }],
    capabilities: [{
      id: 'esb64.native',
      provider: 'esb64',
      mode: 'optional',
      payloads: [],
      accel: 'ESB64Native'
    }]
  });
  validateClosure(accelManifest,espackBuildApi.validateManifest,{libraryVersion:packageInfo.version,accelVersion});
  writeFileSync(join(DIST, 'ESB64.manifest.json'), JSON.stringify(accelManifest, null, 2) + '\n');
  var accelOut = bundleText + '\n' + facadeText + '\n' + ACCELERATOR +
    '// ESB64.accel.jsx - self-extracting single-file bundle (espack 1+n + ESB64 + accelerator)\n';
  writeFileSync(join(DIST, 'ESB64.accel.jsx'), accelOut);
  console.log('[esb64-build] wrote ' + join(DIST, 'ESB64.accel.jsx') + ' (' + accelOut.length + ' bytes)' +
    ' + ESB64.manifest.json + ESB64.facade.jsx');
  minifyAccel(accelOut);
  for(const name of ['ESB64.jsx','vendor-esb64.js','ESB64-runtime.jsx','vendor-esb64-runtime.js','ESB64.facade.jsx','ESB64.accel.jsx','ESB64.accel.min.jsx'])runEstc(['check','dist/'+name,'--no-target'],{tools});
  const artifacts=['ESB64.jsx','vendor-esb64.js','ESB64-runtime.jsx','vendor-esb64-runtime.js','ESB64.facade.jsx','ESB64.accel.jsx','ESB64.accel.min.jsx','ESB64.manifest.json','esb64-core.esm.mjs'].sort().map(name=>{
    const bytes=readFileSync(join(DIST,name));return {name,bytes:bytes.length,sha256:sha256(bytes)};
  });
  writeFileSync(join(DIST,'ESB64.build-inputs.json'),JSON.stringify({schemaVersion:1,qualification:'static-only',
    native:nativeReceipt(native),tools:{estc:tools.estc.version,espack:tools.espack.version,esmin:tools.esmin.version},artifacts},null,2)+'\n');
}

// Minify the accelerated bundle via the adobe-extendscript-minification
// skill's conservative pipeline (UglifyJS + switch repair + directive
// restore + node --check). The espack banner (leading block comment) is
// extracted BEFORE minification and restored after - the conservative
// config strips comments, and the banner identifies the generated artifact.
function minifyAccel(accelOut) {
  var minifyScript=join(tools.esmin.root,'scripts','minify-jsx.py');
  var minifyConfig=join(tools.esmin.root,'configs','conservative.json');
  var m = accelOut.match(/^\/\*[\s\S]*?\*\//);
  var banner = m ? m[0] : '';
  var body = m ? accelOut.substring(m[0].length) : accelOut;
  var bodyPath = join(DIST, '.esb64-accel-bundle.body.jsx');
  var minPath = join(DIST, '.esb64-accel-bundle.min.jsx');
  var localConfig=join(DIST,'.esb64-minify-config.json');
  var profiles=JSON.parse(readFileSync(minifyConfig,'utf8'));
  (Array.isArray(profiles)?profiles:[profiles]).forEach(function(profile){
    if(profile.mangle && typeof profile.mangle==='object')profile.mangle.reserved=(profile.mangle.reserved||[]).concat(['ESPACK','ESPAK','ESB64','__espakB64','__ESB64_ENTRY__','__ESB64_RUNTIME_ENTRY__']);
  });
  writeFileSync(localConfig,JSON.stringify(profiles));
  writeFileSync(bodyPath, body, 'utf8');
  var minBody;
  try{
    execFileSync(python.command,[...python.prefix,minifyScript,'--in',bodyPath,'--config',localConfig,'--out',minPath],{cwd:ROOT,stdio:'inherit',env:minifierEnv(),timeout:300000});
    minBody=readFileSync(minPath,'utf8');
  }finally{rmSync(bodyPath,{force:true});rmSync(minPath,{force:true});rmSync(localConfig,{force:true});}
  var minOut = (banner ? banner + '\n' : '') + minBody;
  var minFinal = join(DIST, 'ESB64.accel.min.jsx');
  writeFileSync(minFinal, minOut, 'utf8');
  console.log('[esb64-build] wrote ' + minFinal + ' (' + minOut.length + ' bytes, banner preserved)');
}

// 3. Production vendor: ESTC applies the gap-fill footer after normalization.
estcBuild('./extendscript.vendor.estc.config.mjs');

// 4. Runtime-only artifacts: tree-shaken atob+btoa core for per-eval injection.
estcBuild('./extendscript.runtime.estc.config.mjs');
estcBuild('./extendscript.runtime-vendor.estc.config.mjs');

// 5. Accelerated self-extracting bundle (when the DLL + espack exist).
if (WANT_ACCEL) {
  await buildAccel();
}

console.log('[esb64-build] wrote ' + join(DIST, 'ESB64.jsx') + ', ' + join(DIST, 'vendor-esb64.js') + ', ' +
  join(DIST, 'vendor-esb64-runtime.js') + ' and ' + join(DIST, 'esb64-core.esm.mjs'));
