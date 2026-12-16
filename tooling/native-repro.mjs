import {spawnSync} from 'node:child_process';
import assert from 'node:assert/strict';
import {ROOT,resolveNative,nativeReceipt} from './toolchain.mjs';
const npm=process.env.npm_execpath;
if(!npm)throw Error('Run npm run verify:native-repro');
async function build(){
  const r=spawnSync(process.execPath,[npm,'run','native-build'],{cwd:ROOT,stdio:'inherit',timeout:180000});
  if(r.error)throw r.error;
  assert.equal(r.status,0,'native-build failed');
  return nativeReceipt(await resolveNative());
}
const first=await build(),second=await build();
assert.deepEqual(second,first,'same-machine source rebuild changed the native byte or input receipt');
console.log(JSON.stringify({ok:true,qualification:'two-build same-machine native byte reproducibility; no native execution',first,second},null,2));