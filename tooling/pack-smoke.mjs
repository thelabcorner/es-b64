import fs from 'node:fs/promises';
import path from 'node:path';
import os from 'node:os';
import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {ROOT,sha256} from './toolchain.mjs';
const npm=process.env.npm_execpath;
if(!npm)throw Error('Run npm run pack:smoke');
function run(cwd,args){
  const r=spawnSync(process.execPath,args,{cwd,encoding:'utf8',timeout:180000});
  if(r.error)throw r.error;
  assert.equal(r.status,0,r.stderr||r.stdout);
  return r.stdout;
}
const receipt=JSON.parse(await fs.readFile(path.join(ROOT,'dist','ESB64.build-inputs.json'),'utf8'));
assert.equal(receipt.qualification,'static-only');assert.equal(receipt.artifacts.length,9);
const temp=await fs.mkdtemp(path.join(os.tmpdir(),'esb64-pack-'));
try{
  // Normal prepack verifies that the prepared lane is current; it must not
  // rebuild or choose a different native input silently.
  const stdout=run(ROOT,[npm,'pack','--json','--pack-destination',temp]);
  const info=JSON.parse(stdout.slice(stdout.lastIndexOf('\n[')+1))[0];
  assert.ok(info&&Array.isArray(info.files)&&typeof info.filename==='string');
  const names=new Set(info.files.map(f=>f.path));
  for(const file of ['LICENSE','README.md','package.json','esb64-build.mjs','tooling/toolchain.mjs','tooling/test-bundle.mjs','tooling/live-policy.mjs','tests/composition-contract.mjs','tests/vendor-verify.mjs','tests/toolchain.test.mjs','dist/ESB64.build-inputs.json',...receipt.artifacts.map(a=>'dist/'+a.name)])assert.ok(names.has(file),'missing pack file '+file);
  for(const file of names)assert.ok(!file.startsWith('.esb64-cache/')&&!file.includes('.bundle.mjs')&&!file.startsWith('node_modules/'),'unexpected pack file '+file);
  const dlls=[...names].filter(n=>n.endsWith('.dll'));
  if(receipt.native.source==='local-native')assert.deepEqual(dlls,['native/bin/ESB64Native.dll']);
  else assert.deepEqual(dlls,[],'released-static pack cannot contain a stale local DLL');
  const consumer=path.join(temp,'consumer');await fs.mkdir(consumer);
  await fs.writeFile(path.join(consumer,'package.json'),JSON.stringify({name:'esb64-consumer-test',version:'1.0.0',private:true,type:'module'}));
  const archive=path.join(temp,info.filename);
  run(consumer,[npm,'install','--ignore-scripts','--no-audit','--no-fund',archive]);
  const installed=path.join(consumer,'node_modules','esb64');
  for(const a of receipt.artifacts){const b=await fs.readFile(path.join(installed,'dist',a.name));assert.equal(b.length,a.bytes,a.name);assert.equal(sha256(b),a.sha256,a.name);}
  assert.deepEqual(JSON.parse(await fs.readFile(path.join(installed,'dist','ESB64.build-inputs.json'),'utf8')),receipt);
  if(dlls.length){
    assert.equal(sha256(await fs.readFile(path.join(installed,dlls[0]))),receipt.native.sha256);
    assert.deepEqual(JSON.parse(await fs.readFile(path.join(installed,'native','bin','ESB64Native.build.json'),'utf8')),receipt.native.build);
    for(const [name,hash] of Object.entries(receipt.native.build.inputs))assert.equal(sha256(await fs.readFile(path.join(installed,name))),hash,name);
  }else assert.ok(!names.has('native/bin/ESB64Native.build.json'));
  run(installed,['tests/vendor-verify.mjs']);
  await fs.writeFile(path.join(consumer,'probe.mjs'),"import assert from 'node:assert/strict';import * as b64 from 'esb64';assert.equal(b64.btoa('foo'),'Zm9v');assert.equal(b64.atob('AA=='),'\\x00');assert.throws(()=>b64.atob('AA='));const text='café 🌐';assert.equal(b64.encodeUtf8(text),Buffer.from(text).toString('base64'));assert.equal(b64.decodeUtf8(b64.encodeUtf8(text)),text);");
  run(consumer,['probe.mjs']);
  const tar=await fs.readFile(archive);
  console.log(JSON.stringify({ok:true,bytes:tar.length,sha256:sha256(tar),entries:names.size,receipt,node:process.version,platform:process.platform,arch:process.arch},null,2));
}finally{await fs.rm(temp,{recursive:true,force:true});}