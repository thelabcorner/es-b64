import assert from 'node:assert/strict';
import vm from 'node:vm';
import {readFileSync} from 'node:fs';
const paths=process.argv.slice(2);
for(const file of paths.length?paths:['dist/vendor-esb64.js','dist/vendor-esb64-runtime.js']){
  const code=readFileSync(file,'utf8');
  const fresh=vm.createContext({});
  vm.runInContext('var atob=undefined,btoa=undefined;\n'+code,fresh,{timeout:10000});
  assert.equal(fresh.btoa('foo'),'Zm9v',file);
  assert.equal(fresh.atob('AA=='),'\x00',file);
  assert.equal(fresh.atob('Z m 8 ='),'fo',file);
  assert.throws(()=>fresh.atob('AA='));
  assert.throws(()=>fresh.btoa('\u0100'));
  const originalAtob=()=> 'existing-atob',originalBtoa=()=> 'existing-btoa';
  const existing=vm.createContext({atob:originalAtob,btoa:originalBtoa});
  vm.runInContext(code,existing,{timeout:10000});
  assert.equal(existing.atob,originalAtob);assert.equal(existing.btoa,originalBtoa);
  const partial=vm.createContext({atob:originalAtob});
  vm.runInContext(code,partial,{timeout:10000});
  assert.equal(partial.atob,originalAtob);assert.equal(partial.btoa('foo'),'Zm9v');
  console.log('[esb64-vendor] PASS: gap fill, error/NUL behavior and host identity preservation '+file);
}
