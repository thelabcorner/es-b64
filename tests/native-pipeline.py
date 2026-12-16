#!/usr/bin/env python3
"""Independent ESABI correctness and paired, same-compiler native benchmarks.
Windows x64; Python stdlib only. C-string inputs exclude NUL by ABI contract.
Run: python tests/native-pipeline.py native/bin/old.dll native/bin/new.dll
"""
import argparse, base64, ctypes as C, json, pathlib, platform, random, re, statistics, tempfile, time
class Value(C.Structure):
    _fields_=[('payload',C.c_void_p),('type',C.c_int32),('reserved',C.c_int32)]
class Library:
    def __init__(self,p):
        self.path=pathlib.Path(p).resolve()
        self.lib=C.CDLL(str(self.path))
        for n in ('b64encode','b64decode','b64decodeToFile'):
            f=getattr(self.lib,n); f.argtypes=[C.POINTER(Value),C.c_int32,C.POINTER(Value)]; f.restype=C.c_int32
        self.lib.ESFreeMem.argtypes=[C.c_void_p]; self.lib.ESFreeMem.restype=None
    def prepare(self,*args):
        bufs=[C.create_string_buffer(a) for a in args]
        av=(Value*len(bufs))(*[Value(C.cast(b,C.c_void_p),4,0) for b in bufs])
        return bufs,av,Value()
    def call_prepared(self,name,prepared,copy=True):
        bufs,av,out=prepared
        out.type=0;out.payload=None
        rc=getattr(self.lib,name)(av,len(av),C.byref(out))
        if rc:return rc,None
        if out.type==0:return rc,None
        if out.type==123:return rc,C.c_int32(out.payload or 0).value
        if out.type!=4:raise AssertionError((name,out.type))
        try:return rc,C.string_at(out.payload) if copy else 1
        finally:self.lib.ESFreeMem(out.payload)
    def call(self,name,*args):return self.call_prepared(name,self.prepare(*args))
def decode_oracle(x):
    y=x.translate(None,b' \t\n\f\r')
    if len(y)%4==0:
        if y.endswith(b'=='):y=y[:-2]
        elif y.endswith(b'='):y=y[:-1]
    if len(y)%4==1 or re.search(rb'[^a-zA-Z0-9+/]',y):return 10001,None
    r=base64.b64decode(y+b'='*((-len(y))%4))
    return 0,None if b'\0' in r else r.decode('latin1').encode('utf8')
def encode_oracle(x):
    try:return 0,base64.b64encode(x.decode('utf8').encode('latin1'))
    except UnicodeError:return 10002,None
def verify(libs,seed):
    rng=random.Random(seed);counts={}
    def check(kind,x,e):
        for lib in libs:
            actual=lib.call(kind,x)
            if actual!=e:raise AssertionError((lib.path.name,kind,x[:100].hex(),actual[0],str(actual[1])[:100],e[0],str(e[1])[:100]))
        counts[kind]=counts.get(kind,0)+1
    for a in range(1,256):
        for b in range(1,256):
            x=bytes((a,b));check('b64encode',x,encode_oracle(x));check('b64decode',x,decode_oracle(x))
    # Sweep every nonzero byte at every position across SIMD block boundaries.
    for i in range(64):
        for b in range(1,256):
            x=b'A'*i+bytes([b])+b'A'*(63-i)
            check('b64decode',x,decode_oracle(x));check('b64encode',x,encode_oracle(x))
    for i in range(6000):
        n=rng.randrange(1025)
        raw=rng.randbytes(n).replace(b'\0',b'\1')
        x=raw.decode('latin1').encode('utf8')
        check('b64encode',x,encode_oracle(x))
        if i%2 and x:
            p=rng.randrange(len(x));x=x[:p]+bytes([rng.randrange(1,256)])+x[p+1:]
            check('b64encode',x,encode_oracle(x))
        x=base64.b64encode(raw)
        if i%4==0:x=x.rstrip(b'=')
        if i%4==1:x=b' \t\r\n'.join(x[j:j+17] for j in range(0,len(x),17))
        if i%4==2 and x:
            p=rng.randrange(len(x));x=x[:p]+bytes([rng.randrange(1,256)])+x[p+1:]
        check('b64decode',x,decode_oracle(x))
    # Full length, padding, dispatch and boundary adversarial cases.
    for n in list(range(129))+[255,256,257,511,512,513,1023,1024,1025,4095,4096,4097,65536,1048576]:
        for raw in [b'A'*n,b'\xff'*n,(b'\x80A\xffB'*(n//4+1))[:n]]:
            x=raw.decode('latin1').encode('utf8');check('b64encode',x,encode_oracle(x))
            x=base64.b64encode(raw);check('b64decode',x,decode_oracle(x))
            y=b'\r\n'.join(x[i:i+76] for i in range(0,len(x),76));check('b64decode',y,decode_oracle(y))
    with tempfile.TemporaryDirectory() as tmp:
        target=pathlib.Path(tmp)/'payload.bin'; path=str(target).encode('utf8')
        for n in list(range(100))+[255,256,257,511,512,513,1024,4096,65536,1048576]:
            raw=rng.randbytes(n);x=base64.b64encode(raw)
            for wire in (x,b'\r\n'.join(x[i:i+76] for i in range(0,len(x),76))):
                for lib in libs:
                    rc,a=lib.call('b64decodeToFile',wire,path)
                    assert rc==0 and a==n and target.read_bytes()==raw,(lib.path,n,rc,a)
                counts['b64decodeToFile']=counts.get('b64decodeToFile',0)+1
        for lib in libs:
            target.write_bytes(b'preserved')
            assert lib.call('b64decodeToFile',b'AAAA!!!!',path)[0]==10001 and target.read_bytes()==b'preserved'
    print('oracle cases per DLL',counts,'total comparisons',sum(counts.values())*len(libs),'PASS',flush=True)
    return counts
def payload(kind,n,rng):
    if kind=='ascii':
        p=b'<path d="M10 20 L30 40" fill="#000"/>'
        return (p*(n//len(p)+1))[:n]
    if kind=='sparse':
        v=bytearray(payload('ascii',n,rng))
        for i in range(53,n,101):v[i]=rng.randrange(128,256)
        return bytes(v)
    if kind=='dense':return bytes(b|128 for b in rng.randbytes(n))
    return rng.randbytes(n).replace(b'\0',b'\1')
def bench(libs,seed,rounds,ops):
    rng=random.Random(seed);rows=[]
    for op in ops:
        kinds=['ascii','sparse','mixed','dense'] if op=='b64encode' else ['ascii','sparse','mixed','dense','mime','whitespace']
        for n in [256,4096,65536,1048576,8388608]:
            for kind in kinds:
                raw=payload('mixed' if kind in ('mime','whitespace') else kind,n,rng)
                if op=='b64encode':wire=raw.decode('latin1').encode('utf8');expect=base64.b64encode(raw)
                else:
                    wire=base64.b64encode(raw);expect=raw.decode('latin1').encode('utf8')
                    if kind=='mime':wire=b'\r\n'.join(wire[i:i+76] for i in range(0,len(wire),76))
                    if kind=='whitespace':wire=b' \t'.join(wire[i:i+4] for i in range(0,len(wire),4))
                prepared={l.path.name:l.prepare(wire) for l in libs}
                for l in libs:assert l.call_prepared(op,prepared[l.path.name])==(0,expect)
                it=max(3,min(2000,(1<<21)//n))
                samples={l.path.name:[] for l in libs}
                for ri in range(rounds):
                    order=libs[:];rng.shuffle(order)
                    for l in order:
                        p=prepared[l.path.name];t=time.perf_counter_ns()
                        for j in range(it):
                            r,a=l.call_prepared(op,p,False)
                            if r!=0 or a!=1:raise AssertionError((l.path,r,a))
                        samples[l.path.name].append((time.perf_counter_ns()-t)/it/1000)
                baseline=samples[libs[0].path.name];summary={}
                for k,v in samples.items():
                    ratios=[a/b for a,b in zip(baseline,v)]
                    summary[k]={'median_us':statistics.median(v),'iqr_us':statistics.quantiles(v,n=4)[2]-statistics.quantiles(v,n=4)[0],'paired_speedup':statistics.median(ratios)}
                row={'op':op,'kind':kind,'bytes':n,'iterations':it,'samples_us':samples,'summary':summary};rows.append(row)
                print(op,kind,n,[(k,round(v['median_us'],2),round(v['paired_speedup'],2)) for k,v in summary.items()],flush=True)
    return rows
def main():
    ap=argparse.ArgumentParser();ap.add_argument('dll',nargs='+');ap.add_argument('--mode',choices=['verify','bench','both'],default='both')
    ap.add_argument('--op',choices=['encode','decode','both'],default='both');ap.add_argument('--rounds',type=int,default=7);ap.add_argument('--seed',type=int,default=9871);ap.add_argument('--output',default='native-pipeline-results.json');a=ap.parse_args()
    if a.rounds<4:ap.error('rounds must be >=4')
    libs=[Library(p) for p in a.dll]
    result={'platform':platform.platform(),'python':platform.python_version(),'seed':a.seed,'dlls':[str(l.path) for l in libs]}
    if a.mode!='bench':result['verification']=verify(libs,a.seed)
    if a.mode!='verify':result['bench']=bench(libs,a.seed,a.rounds,['b64encode','b64decode'] if a.op=='both' else ['b64'+a.op])
    pathlib.Path(a.output).write_text(json.dumps(result,indent=2),encoding='utf8')
if __name__=='__main__':main()
