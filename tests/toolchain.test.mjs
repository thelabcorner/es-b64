import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs/promises';
import os from 'node:os';
import path from 'node:path';
import {spawnSync} from 'node:child_process';
import {ROOT,resolveTools,compositionApis,resolveNative,lockedAsset,RELEASES,sha256,validateClosure,NATIVE_PIN,NATIVE_INPUTS} from '../tooling/toolchain.mjs';
import {selectLiveModes} from '../tooling/live-policy.mjs';
const run=(args,env=process.env)=>spawnSync(process.execPath,args,{cwd:ROOT,env,encoding:'utf8',timeout:30000});
const snapshot=async()=>Object.fromEntries(await Promise.all((await fs.readdir(path.join(ROOT,'dist'),{withFileTypes:true})).filter(n=>n.isFile()).map(n=>n.name).sort().map(async n=>[n,sha256(await fs.readFile(path.join(ROOT,'dist',n)))])));
test('explicit tools and old sibling overrides fail before output mutation',async()=>{
  const tools=resolveTools({composition:true,env:{}});
  for(const [key,selected] of [['ESTC_ROOT',tools.estc],['ESPACK_ROOT',tools.espack],['ESMIN_ROOT',tools.esmin]]){
    assert.equal(selected.source,'locked-package');
    assert.throws(()=>resolveTools({composition:true,env:{[key]:''}}),/set but empty/);
    assert.throws(()=>resolveTools({composition:true,env:{[key]:path.join(ROOT,'.missing')}}),/incomplete/);
    const before=await snapshot(),result=run(['esb64-build.mjs','--accel','--released-native'],{...process.env,[key]:path.join(ROOT,'.missing')});
    assert.notEqual(result.status,0);assert.match(result.stderr,/incomplete/);assert.deepEqual(await snapshot(),before);
  }
  assert.throws(()=>resolveTools({composition:true,env:{ESTC_DISABLE_GATE:'1'}}),/cannot be disabled/);
  for(const env of [{ESB64_RUNTIME_PATH:'legacy'},{ESB64_ACCEL_PATH:'legacy'},{ESB64_PYTHON:''}]){
    const before=await snapshot(),r=run(['esb64-build.mjs','--accel','--released-native'],{...process.env,...env});
    assert.notEqual(r.status,0);assert.match(r.stderr,/owner build|set but empty/);assert.deepEqual(await snapshot(),before);
  }
  assert.notEqual(run(['esb64-build.mjs','--released-native']).status,0);
});
test('shared release manifest closes the SCC; corrupted cache and missing local native fail closed',async()=>{
  const {buildApi}=await compositionApis(resolveTools({composition:true,env:{}}));
  const asset=await lockedAsset('manifest');
  const upstream=validateClosure(JSON.parse(asset.bytes.toString('utf8')),buildApi.validateManifest);
  const native=await resolveNative({released:true,validateManifest:buildApi.validateManifest});
  assert.equal(native.manifestSha256,asset.sha256);
  assert.equal(native.sha256,upstream.accel.sha256);
  const dir=await fs.mkdtemp(path.join(os.tmpdir(),'esb64-assets-'));
  try{
    await assert.rejects(resolveNative({root:dir}),/local native DLL missing/);
    const cache=path.join(dir,'.esb64-cache',RELEASES.manifest.sha256,RELEASES.manifest.name);
    await fs.mkdir(path.dirname(cache),{recursive:true});
    const bad=Buffer.from(asset.bytes);bad[0]^=1;await fs.writeFile(cache,bad);
    await assert.rejects(resolveNative({root:dir,released:true,validateManifest:buildApi.validateManifest}),/digest/);
    const invalid=structuredClone(upstream);invalid.entries=[];
    assert.throws(()=>validateClosure(invalid,buildApi.validateManifest));
  }finally{await fs.rm(dir,{recursive:true,force:true});}
});
test('ESTC checks every requested file, not only the first',async()=>{
  const dir=await fs.mkdtemp(path.join(os.tmpdir(),'esb64-check-'));
  try{
    const good=path.join(dir,'good.jsx'),bad=path.join(dir,'bad.jsx');
    await fs.writeFile(good,'var x=1;\n');await fs.writeFile(bad,'var = ;\n');
    const r=run(['tooling/toolchain.mjs','check',good,bad,'--no-target']);
    assert.notEqual(r.status,0);assert.match(r.stdout,/PASS: .*good\.jsx/);assert.match(r.stdout,/FAIL: .*bad\.jsx/);
  }finally{await fs.rm(dir,{recursive:true,force:true});}
});
test('fuzz and vendor gates cannot vacuously pass',async()=>{
  for(const args of [['tests/fuzz.mjs','0'],['tests/fuzz.mjs','1.2'],['tests/fuzz.mjs','2','NaN'],['tests/fuzz.mjs','2','']]){
    const r=run(args);assert.notEqual(r.status,0);assert.match(r.stderr,/Invalid ESB64 fuzz controls/);
  }
  const dir=await fs.mkdtemp(path.join(os.tmpdir(),'esb64-vendor-'));
  try{
    const bad=path.join(dir,'bad.js');await fs.writeFile(bad,'var atob=function(){return "bad";};var btoa=atob;');
    const r=run(['tests/vendor-verify.mjs',bad]);assert.notEqual(r.status,0);assert.match(r.stderr,/AssertionError/);
  }finally{await fs.rm(dir,{recursive:true,force:true});}
});
test('live policy requires explicit mode and does not downgrade missing native coverage',()=>{
  const full={vendorExists:true,accelExists:true,localQualified:true},portable={vendorExists:true,accelExists:false,localQualified:false};
  assert.deepEqual(selectLiveModes([],full),['es3','native']);
  assert.deepEqual(selectLiveModes(['--mode','es3'],portable),['es3']);
  assert.throws(()=>selectLiveModes([],portable),/local-native/);
  assert.throws(()=>selectLiveModes(['--mode','native'],{...full,localQualified:false}),/local-native/);
  assert.throws(()=>selectLiveModes(['--mode','typo'],full),/Expected --mode/);
});

test('local receipt binds the exact native and build inputs rather than accepting a filename',async()=>{
  const dir=await fs.mkdtemp(path.join(os.tmpdir(),'esb64-native-receipt-'));
  try{
    const bin=path.join(dir,'native','bin');await fs.mkdir(bin,{recursive:true});
    const file=path.join(bin,'ESB64Native.dll');
    // Deliberately inert fixture bytes; this is only a consistency test.
    const bytes=Buffer.from('not an executable; receipt consistency fixture');
    await fs.writeFile(file,bytes);
    await assert.rejects(resolveNative({root:dir}),/lacks a current source build receipt/);
    const inputs={};
    for(const name of NATIVE_INPUTS){
      const target=path.join(dir,name);await fs.mkdir(path.dirname(target),{recursive:true});
      const input=Buffer.from('fixture '+name);await fs.writeFile(target,input);inputs[name]=sha256(input);
    }
    const receipt={schemaVersion:1,esabiCommit:NATIVE_PIN,compilerLane:'msvc',inputs,bytes:bytes.length,sha256:sha256(bytes)};
    const receiptFile=path.join(bin,'ESB64Native.build.json');await fs.writeFile(receiptFile,JSON.stringify(receipt));
    assert.equal((await resolveNative({root:dir})).sha256,receipt.sha256);
    await fs.writeFile(path.join(dir,NATIVE_INPUTS[0]),'changed input');
    await assert.rejects(resolveNative({root:dir}),/input changed/);
    await fs.writeFile(file,'different bytes');
    await assert.rejects(resolveNative({root:dir}),/identity mismatch/);
  }finally{await fs.rm(dir,{recursive:true,force:true});}
});
