#!/usr/bin/env node
import {readFileSync,writeFileSync,existsSync} from 'node:fs';
import {resolve,dirname,join} from 'node:path';
import {fileURLToPath,pathToFileURL} from 'node:url';
import {createHash} from 'node:crypto';
const root=resolve(dirname(fileURLToPath(import.meta.url)),'..');
if(!process.env.ESTC_ROOT)process.env.ESTC_ROOT=join(root,'node_modules','extendscript-toolchain');
const {createLegacyComToolV2Runner}=await import(pathToFileURL(join(process.env.ESTC_ROOT,'src/comtool-v2-compat.mjs')).href);
const probe=function probe(path,mode,vectors,bench,outputPath){
  var g=$.global, names=["ESB64","ESPAK","ESPACK","atob","btoa"], prior=[],had=[],i;
  for(i=0;i<names.length;i++){had[i]=Object.prototype.hasOwnProperty.call(g,names[i]);prior[i]=g[names[i]];g[names[i]]=undefined;}
  try{
    $.evalFile(File(path));
    g=$.global;
    var lib=g.ESB64;
    if(!lib)throw Error("facade missing");
    var isNative=lib.acceleration==="native";
    if(isNative!==(mode==="native"))throw Error("mode "+lib.acceleration+" error "+(g.ESPAK?g.ESPAK.lastError():""));
    function fromHex(s){var r="",i;for(i=0;i<s.length;i+=4)r+=String.fromCharCode(parseInt(s.substring(i,i+4),16));return r;}
    function hex(s){var r="",i,c;for(i=0;i<s.length;i++){c=s.charCodeAt(i).toString(16);r+=("0000"+c).slice(-4);}return r;}
    var errors=[],fail=0,failuresByOp={},v,x,e,r,thrown,err;
    for(i=0;i<vectors.length;i++){
      v=vectors[i];x=fromHex(v[1]);e=v[2]===null?null:fromHex(v[2]);r=null;thrown=false;err="";
      try{r=lib[v[0]](x);}catch(ex){thrown=true;err=ex.name;}
      if((e===null&&(!thrown||err!==v[3]))||(e!==null&&(thrown||r!==e))){
        fail++;failuresByOp[v[0]]=(failuresByOp[v[0]]||0)+1;if(errors.length<12)errors[errors.length]=i+":"+v[0]+":"+v[1].substring(0,100)+":"+v[2]+":"+(thrown?err:hex(String(r)).substring(0,100));
      }
    }
    var rows=["engine="+$.version,"mode="+(isNative?"native":"es3"),"vectors="+vectors.length,"failed="+fail];
    if(fail){for(var k in failuresByOp)rows.push(k+" failures="+failuresByOp[k]);return rows.concat(errors).join("\n");}
    var customA=function(){return "customA";},customB=function(){return "customB";};
    g.atob=customA;g.btoa=customB;lib.install();
    if(g.atob!==customA||g.btoa!==customB)throw Error("gap-fill clobbered caller functions");
    lib.install({forceReplace:true});
    if(g.atob("Zg==")!=="f"||g.btoa("f")!=="Zg==")throw Error("force install wrong");
    if(isNative&&(g.atob!==lib.atob||g.btoa!==lib.btoa))throw Error("force install not native");
    rows[rows.length]="install=PASS";
    if(isNative){
      var ep=g.ESPAK;
      if(!ep.accelReady()||lib.atob===lib.atobLane||lib.btoa===lib.btoaLane)throw Error("native not attached");
      rows[rows.length]="accelPath="+ep.accelPath();
      var loaded=ep.load("ESB64Native");
      if(!loaded.ok||!loaded.lib)throw Error("native direct load failed "+loaded.error);
      if(loaded.lib.b64encode("a"+String.fromCharCode(255))!=="Yf8=")throw Error("direct encode");
      if(loaded.lib.b64decode("Yf8=")!=="a"+String.fromCharCode(255))throw Error("direct decode");
      if(typeof loaded.lib.b64decode("AA==")!=="undefined")throw Error("NUL sentinel");
      if(loaded.lib.b64decodeToFile("AAECA/8=",outputPath)!==5)throw Error("binary file direct");
      if(typeof loaded.lib.b64encodeUtf8!=="function"||typeof loaded.lib.b64decodeUtf8!=="function")throw Error("direct Unicode exports missing");
      var unicode=String.fromCharCode(0xe9,0x65e5);
      if(loaded.lib.b64encodeUtf8(unicode)!=="w6nml6U="||loaded.lib.b64decodeUtf8("w6nml6U=")!==unicode)throw Error("direct Unicode channel");
      if(typeof loaded.lib.b64decodeUtf8("AA==")!=="undefined"||typeof loaded.lib.b64decodeUtf8("4ICA")!=="undefined")throw Error("direct Unicode fallback sentinel");
      rows[rows.length]="direct=PASS";
    }
    function grow(s,n){var r=s;while(r.length<n)r+=r;return r.substring(0,n);}
    function median(a){var b=a.slice(0);b.sort(function(x,y){return x-y;});return b[Math.floor(b.length/2)];}
    for(i=0;i<bench.length;i++){
      var b=bench[i],a=[],j,t,input,expected;
      for(j=0;j<b[1].length;j++){
        var pat=fromHex(b[1][j][0]),exp=fromHex(b[1][j][1]),count=b[2];
        input=grow(pat,pat.length*count);expected=grow(exp,exp.length*count);
        t=$.hiresTimer;r=lib[b[0]](input);t=$.hiresTimer;
        if(r!==expected)throw Error("bench mismatch "+b[0]);
        a[j]=t;
      }
      rows[rows.length]="bench "+b[0]+" inputChars="+input.length+" medianUs="+median(a)+" samples="+a.join(",");
    }
    return rows.join("\n");
  }finally{g=$.global;for(i=0;i<names.length;i++){if(had[i])g[names[i]]=prior[i];else {try{delete g[names[i]];}catch(ex){g[names[i]]=prior[i];}}}}
};
const td=new TextDecoder('utf-8',{ignoreBOM:true}),te=new TextEncoder();
function hex(s){let r='';for(let i=0;i<s.length;i++)r+=s.charCodeAt(i).toString(16).padStart(4,'0');return r}
let seed=4123;function rnd(){seed=(Math.imul(seed,1664525)+1013904223)>>>0;return seed>>>24}
const vectors=[];
function add(k,x,e,err){vectors.push([k,hex(x),e===null?null:hex(e),err||null])}
function oracle(k,x,fn){try{add(k,x,fn(x))}catch(e){add(k,x,null,e.name)}}
for(const a of [0,1,0x7f,0x80,0xbf,0xc0,0xc1,0xc2,0xdf,0xe0,0xed,0xef,0xf0,0xf4,0xf5,0xff]){
  for(let b=0;b<256;b+=3){const x=Buffer.from([a,b]);add('utf8Decode',x.toString('latin1'),td.decode(x));}
}
for(let i=0;i<600;i++){
  const x=Buffer.from(Array.from({length:1+i%43},rnd)),latin=x.toString('latin1'),b64=x.toString('base64');
  add('btoa',latin,b64);add('atob',b64,latin);add('decodeUtf8',b64,td.decode(x));
  if(i%5===0)add('atob',b64.replace(/.{4}/g,'$& \r\n'),latin);
}
for(const x of ['','A','AA','AA=','AA==','AAA','AAAA','AA===','A A = =','A\tA==','A\vA==','A\0A==','AAAA\n','YQ==\r','YQ==\u2028','====','Zg=','ab==','/A','//A','\u00ff','__proto__','constructor'])oracle('atob',x,atob);
for(const x of ['\0','\0a','\0b','a\0b','a\0c','\u00ff','__proto__','constructor','\u0100','\ud800'])oracle('btoa',x,btoa);
for(let i=0;i<300;i++){
  const a=0xd800+((i*71)&2047),b=0xd800+((i*137)&2047);
  const x='prefix'+String.fromCharCode(a,b)+'suffix'+(i%2?'日本😀':'');
  add('utf8Encode',x,Buffer.from(te.encode(x)).toString('latin1'));
  add('encodeUtf8',x,Buffer.from(te.encode(x)).toString('base64'));
}
const bench=[];
for(const x of ['\ufeff','\ufffe','\uffff','\u0000','\u0001','\udbff\udfff','\ue000','a\ud800b','\udc00z','a\u0000b','\ufeff日本😀']){
  const bytes=Buffer.from(te.encode(x)), b64=bytes.toString('base64');
  add('encodeUtf8',x,b64);add('decodeUtf8',b64,td.decode(bytes));
}
for(let i=0;i<1024;i++){
  let cp=(Math.imul(i,104729)>>>0)%0x110000;
  if(cp>=0xd800&&cp<=0xdfff)cp+=0x800;
  const x=String.fromCodePoint(cp),bytes=Buffer.from(te.encode(x)),b64=bytes.toString('base64');
  add('encodeUtf8',x,b64);add('decodeUtf8',b64,x);
}
for(const op of ['btoa','atob','encodeUtf8','decodeUtf8']){
  const ps=[];
  for(let j=0;j<5;j++){
    let text=op==='btoa'||op==='atob'?'A'+j+'éÿÏabc1234567890XYZuvw!':'svg'+j+' é日本語😀 ';
    let byte=op==='btoa'||op==='atob'?Buffer.from(text,'latin1'):Buffer.from(text,'utf8');
    while(byte.length%3){text+='x';byte=op==='btoa'||op==='atob'?Buffer.from(text,'latin1'):Buffer.from(text,'utf8');}
    const b64=byte.toString('base64');
    ps.push(op==='atob'||op==='decodeUtf8'?[hex(b64),hex(text)]:[hex(text),hex(b64)]);
  }
  bench.push([op,ps,2048]);
}
const artifacts=[['vendor-esb64.js','es3'],['ESB64.accel.jsx','native'],['ESB64.accel.min.jsx','native']];
const selected=process.argv.slice(2);
const dll=join(root,'native/bin/ESB64Native.dll'),expectedHash=createHash('sha256').update(readFileSync(dll)).digest('hex');
const com=createLegacyComToolV2Runner({leaseWaitMs:10000});
try{
 for(const [file,mode] of artifacts){
  if(selected.length&&!selected.includes(file))continue;
  const path=join(root,'dist',file);if(!existsSync(path))throw Error('Missing '+path);
  const outputPath=join(root,'dist','qualification-payload.bin');
  const body='('+probe.toString()+')('+JSON.stringify(path.replaceAll('\\','/'))+','+JSON.stringify(mode)+','+JSON.stringify(vectors)+','+JSON.stringify(bench)+','+JSON.stringify(outputPath.replaceAll('\\','/'))+');';
  const generated=join(root,'dist','qualification-live.generated.jsx');writeFileSync(generated,body);
  const r=com.run(['eval','--file',generated],{timeoutMs:120000});
  console.log(file,JSON.stringify(r));
  if(!r.ok||!r.result||!String(r.result).includes('failed=0'))throw Error('qualification failed '+file);
  if(mode==='native'){
    const extracted=String(r.result).split('\n').find(l=>l.startsWith('accelPath=')).slice(10);
    const actual=createHash('sha256').update(readFileSync(extracted)).digest('hex');
    if(actual!==expectedHash)throw Error('extracted DLL digest mismatch');
    if(!readFileSync(outputPath).equals(Buffer.from([0,1,2,3,255])))throw Error('native binary file mismatch');
    console.log('native SHA-256 verified',actual);
  }
  writeFileSync(join(root,'dist',file+'.qualification.txt'),String(r.result));
 }
}finally{com.close();}
