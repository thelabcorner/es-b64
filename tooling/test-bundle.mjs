import {build} from 'esbuild';
import {randomUUID} from 'node:crypto';
import {join,dirname} from 'node:path';
import {rm} from 'node:fs/promises';
import {pathToFileURL} from 'node:url';

export async function runBundledTest(entry,output){
  const file=join(dirname(output),'.esb64-test-'+randomUUID()+'.bundle.mjs');
  try{
    await build({entryPoints:[entry],outfile:file,bundle:true,format:'esm',platform:'node',target:'es2019',logLevel:'warning'});
    return await import(pathToFileURL(file).href);
  }finally{await rm(file,{force:true});}
}