import fs from 'node:fs/promises';
import {readFileSync,statSync} from 'node:fs';
import {createHash,randomUUID} from 'node:crypto';
import {spawnSync} from 'node:child_process';
import path from 'node:path';
import {fileURLToPath,pathToFileURL} from 'node:url';
export const ROOT=path.dirname(path.dirname(fileURLToPath(import.meta.url)));
// Historical release lock, independent from the selected ESPACK installation.
// The released manifest is the only release-composition input; no raw DLL
// is fetched, executed, or written into the local-native source lane.
export const RELEASES=Object.freeze({
  manifest:{name:'ESB64.manifest.json',url:'https://github.com/thelabcorner/es-b64/releases/download/v1.3.0/ESB64.manifest.json',bytes:43359,sha256:'93dd5432660d666a425b628cb434d25a0f199ec8400dc2af9a6074d0aaffdfae'}
});
export const RELEASED_ACCEL=Object.freeze({bytes:9728,sha256:'f40f00cd79e479df2419fb77a84b1390e53671016186ee5c10aa6b7fa9cace88'});
export const NATIVE_PIN='3e99040c43cef573b477ad372b2a3a96c4d3a7d7';
export const NATIVE_INPUTS=['native/espk-b64.c','native/build.ps1','deps/esabi/include/esabi/esabi.h','deps/esabi/include/esabi/externalobject.h','deps/esabi/include/esabi/value.h','deps/esabi/LICENSE'];
export const sha256=bytes=>createHash('sha256').update(bytes).digest('hex');
function explicit(env,key){
  if(!Object.hasOwn(env,key))return undefined;
  if(typeof env[key]!=='string'||!env[key].trim())throw Error('ESB64: '+key+' is set but empty');
  return env[key];
}
function tool(root,env,key,name,version,files){
  const override=explicit(env,key);
  const location=override?path.resolve(override):path.join(root,'node_modules',name);
  let pkg;
  try{
    pkg=JSON.parse(readFileSync(path.join(location,'package.json'),'utf8'));
    for(const file of files)if(!statSync(path.join(location,file)).isFile())throw Error('not a file: '+file);
  }catch(error){throw Error('ESB64: incomplete '+name+' installation at '+location+'; run npm ci or supply '+key,{cause:error});}
  if(pkg.name!==name||pkg.version!==version)throw Error('ESB64: incompatible tool identity at '+location+'; expected '+name+'@'+version);
  return {root:location,name,version,source:override?key:'locked-package'};
}
export function resolveTools({root=ROOT,env=process.env,composition=false}={}){
  if(Number(process.versions.node.split('.')[0])<20)throw Error('ESB64: Node 20+ required');
  const estc=tool(root,env,'ESTC_ROOT','extendscript-toolchain','0.2.0',['bin/estc.mjs','src/check-jsx.mjs']);
  const selected={estc,estcCli:path.join(estc.root,'bin','estc.mjs')};
  if(composition){
    if(env.ESTC_DISABLE_GATE==='1')throw Error('ESB64: ESTC packaging gate cannot be disabled');
    selected.espack=tool(root,env,'ESPACK_ROOT','espack','0.5.0',['espack-build.mjs','espack-merge.mjs','espack-libraries.mjs']);
    selected.esmin=tool(root,env,'ESMIN_ROOT','es-min','1.0.0',['scripts/minify-jsx.py','scripts/minify-worker.mjs','configs/conservative.json']);
  }
  return selected;
}
export function runEstc(args,{root=ROOT,env=process.env,tools=resolveTools({root,env})}={}){
  const result=spawnSync(process.execPath,[tools.estcCli,...args],{cwd:root,env,stdio:'inherit',timeout:120000});
  if(result.error)throw result.error;
  if(result.status!==0)throw Error('ESB64: ESTC exited '+result.status);
}
export async function loadLiveRunner({root=ROOT,env=process.env}={}){
  const {estc}=resolveTools({root,env});
  const adapter=await import(pathToFileURL(path.join(estc.root,'src','comtool-v2-compat.mjs')).href);
  if(typeof adapter.createLegacyComToolV2Runner!=='function')throw Error('ESB64: ESTC COMTool V2 adapter unavailable');
  return adapter.createLegacyComToolV2Runner;
}
export async function compositionApis(tools){
  const previous=process.env.ESTC_ROOT;
  process.env.ESTC_ROOT=tools.estc.root;
  try{
    const buildApi=await import(pathToFileURL(path.join(tools.espack.root,'espack-build.mjs')).href);
    const mergeApi=await import(pathToFileURL(path.join(tools.espack.root,'espack-merge.mjs')).href);
    const libraries=await import(pathToFileURL(path.join(tools.espack.root,'espack-libraries.mjs')).href);
    if(typeof buildApi.renderBundle!=='function'||typeof buildApi.validateManifest!=='function'||typeof buildApi.makeManifest!=='function'||typeof mergeApi.merge!=='function'||typeof libraries.libraryFromFile!=='function')throw Error('ESB64: ESPACK manifest-v2 API unavailable');
    return {buildApi,mergeApi,libraries};
  }finally{if(previous===undefined)delete process.env.ESTC_ROOT;else process.env.ESTC_ROOT=previous;}
}
async function boundedRead(file,limit){
  const st=await fs.stat(file);
  if(!st.isFile()||st.size<1||st.size>limit)throw Error('ESB64: invalid asset size at '+file);
  const bytes=await fs.readFile(file);
  if(!bytes.length||bytes.length>limit)throw Error('ESB64: asset exceeds bound');
  return bytes;
}
export async function lockedAsset(id,root=ROOT){
  const a=Object.hasOwn(RELEASES,id)?RELEASES[id]:null;
  if(!a)throw Error('Unknown ESB64 release asset: '+id);
  const file=path.join(root,'.esb64-cache',a.sha256,a.name);
  let bytes,downloaded=false;
  try{bytes=await boundedRead(file,a.bytes);}
  catch(error){
    if(error.code!=='ENOENT')throw error;
    const res=await fetch(a.url,{signal:AbortSignal.timeout(30000)});
    if(!res.ok||!res.body)throw Error(a.name+' HTTP '+res.status);
    let total=0;const parts=[];
    for await(const chunk of res.body){total+=chunk.byteLength;if(total>a.bytes)throw Error(a.name+' exceeds locked size');parts.push(Buffer.from(chunk));}
    bytes=Buffer.concat(parts);downloaded=true;
  }
  if(bytes.length!==a.bytes||sha256(bytes)!==a.sha256)throw Error('ESB64: release asset digest/length mismatch: '+a.name);
  if(downloaded){
    await fs.mkdir(path.dirname(file),{recursive:true});
    const temporary=file+'.'+randomUUID()+'.tmp';
    try{await fs.writeFile(temporary,bytes,{flag:'wx'});await fs.rename(temporary,file);}
    finally{await fs.rm(temporary,{force:true});}
  }
  return {file,bytes,sha256:a.sha256,source:'locked-release'};
}
export function validateClosure(manifest,validateManifest,{libraryVersion='1.3.0',accelVersion='2'}={}){
  validateManifest(manifest,'ESB64 composition manifest');
  const lib=manifest.libraries?.[0],accel=manifest.accel;
  if(manifest.version!==2||manifest.composer?.name!=='espack'||manifest.composer?.version!=='0.5.0'||
    manifest.libraries?.length!==1||lib?.id!=='esb64'||lib.version!==libraryVersion||lib.activation?.global!=='ESB64'||
    lib.requires?.length!==0||manifest.entries?.length!==1||manifest.entries[0].id!=='esb64'||manifest.entries[0].range!=='='+libraryVersion||
    manifest.payloads.length!==0||accel?.name!=='ESB64Native'||accel.version!==accelVersion||accel.fileName!=='ESB64Native_v'+accelVersion+'.dll'||
    manifest.capabilities?.length!==1||manifest.capabilities[0].id!=='esb64.native'||manifest.capabilities[0].provider!=='esb64'||
    manifest.capabilities[0].mode!=='optional'||manifest.capabilities[0].accel!=='ESB64Native'||manifest.capabilities[0].payloads.length!==0)
    throw Error('ESB64: expected single-owner manifest-v2 closure with one shared accelerator');
  return manifest;
}
export async function resolveNative({root=ROOT,released=false,validateManifest}={}){
  if(released){
    const asset=await lockedAsset('manifest',root);
    const manifest=validateClosure(JSON.parse(asset.bytes.toString('utf8')),validateManifest);
    const bytes=Buffer.from(manifest.accel.b64,'base64'),digest=sha256(bytes);
    if(bytes.length!==RELEASED_ACCEL.bytes||digest!==RELEASED_ACCEL.sha256)throw Error('ESB64: released shared accelerator digest/length mismatch');
    return {bytes,sha256:digest,source:'locked-release',manifestSha256:asset.sha256};
  }
  const file=path.join(root,'native','bin','ESB64Native.dll');
  let bytes;
  try{bytes=await boundedRead(file,2*1024*1024);}
  catch(error){throw Error('ESB64: local native DLL missing or invalid; run npm run native-build, or explicitly choose --released-native for static composition',{cause:error});}
  const digest=sha256(bytes);
  let build;
  try{build=JSON.parse((await boundedRead(path.join(root,'native','bin','ESB64Native.build.json'),32768)).toString('utf8'));}
  catch(error){throw Error('ESB64: local native DLL lacks a current source build receipt; run npm run native-build',{cause:error});}
  if(build.schemaVersion!==1||build.esabiCommit!==NATIVE_PIN||!['clang-lld','msvc'].includes(build.compilerLane)||
    build.bytes!==bytes.length||build.sha256!==digest||!build.inputs||Object.keys(build.inputs).length!==NATIVE_INPUTS.length)
    throw Error('ESB64: local native receipt identity mismatch; rebuild native source');
  for(const name of NATIVE_INPUTS){
    const input=await boundedRead(path.join(root,name),2*1024*1024);
    if(sha256(input)!==build.inputs[name])throw Error('ESB64: local native build input changed: '+name);
  }
  return {file,bytes,sha256:digest,source:'local-native',build};
}
export function nativeReceipt(native){
  const r={source:native.source,bytes:native.bytes.length,sha256:native.sha256};
  if(native.manifestSha256)r.manifestSha256=native.manifestSha256;
  if(native.build)r.build=native.build;
  return r;
}
export function resolvePython(env=process.env){
  const override=explicit(env,'ESB64_PYTHON');
  const candidates=override?[[override,[]]]:process.platform==='win32'?[['python',[]],['py',['-3']]]:[['python3',[]],['python',[]]];
  for(const [command,prefix] of candidates){
    const r=spawnSync(command,[...prefix,'--version'],{encoding:'utf8',timeout:10000});
    if(!r.error&&r.status===0&&/^Python 3\./.test((r.stdout||r.stderr||'').trim()))return {command,prefix};
  }
  throw Error('ESB64: Python 3 required for composition; check ESB64_PYTHON');
}
export function minifierEnv(env=process.env){
  const next={...env},key=Object.keys(next).find(k=>k.toLowerCase()==='path')||'PATH',old=next[key]||'';
  for(const k of Object.keys(next))if(k.toLowerCase()==='path')delete next[k];
  next[key]=path.dirname(process.execPath)+path.delimiter+old;
  return next;
}
if(process.argv[1]&&path.resolve(process.argv[1])===fileURLToPath(import.meta.url)){
  const [command,...args]=process.argv.slice(2);
  if(command!=='check')throw Error('ESB64: expected check command');
  const files=args.filter(x=>!x.startsWith('--')),flags=args.filter(x=>x.startsWith('--'));
  if(!files.length)throw Error('ESB64: no files to check');
  const tools=resolveTools();
  // Historical ESTC only checks its first positional input.
  for(const file of files)runEstc(['check',file,...flags],{tools});
}
