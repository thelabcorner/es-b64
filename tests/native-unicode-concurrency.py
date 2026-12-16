"""Strict Unicode ABI and concurrent allocator/codec regression tests."""
import base64, ctypes as C, random, sys, concurrent.futures
from pathlib import Path
from importlib.util import spec_from_file_location,module_from_spec
spec=spec_from_file_location('pipeline',Path(__file__).with_name('native-pipeline.py'))
p=module_from_spec(spec);spec.loader.exec_module(p)
def strict_decode(raw):
    if b'\0' in raw:return (0,None)
    try:raw.decode('utf8');return (0,raw)
    except UnicodeError:return (0,None)
def configure(path):
    lib=p.Library(path)
    for name in ('b64encodeUtf8','b64decodeUtf8'):
        f=getattr(lib.lib,name);f.argtypes=[C.POINTER(p.Value),C.c_int32,C.POINTER(p.Value)];f.restype=C.c_int32
    return lib
def verify(lib):
    count=0
    for a in range(1,256):
        for b in range(1,256):
            raw=bytes((a,b));expected=strict_decode(raw)
            assert lib.call('b64encodeUtf8',raw)==(0,base64.b64encode(raw) if expected[1] is not None else None),(a,b)
            assert lib.call('b64decodeUtf8',base64.b64encode(raw))==expected,(a,b)
            count+=2
    rng=random.Random(4123)
    for i in range(10000):
        raw=rng.randbytes(i%97)
        assert lib.call('b64decodeUtf8',base64.b64encode(raw))==strict_decode(raw)
        cp=rng.randrange(0x110000)
        if 0xd800<=cp<=0xdfff:cp=0xfffd
        raw=(chr(cp)+'Aé日本😀').encode('utf8')
        if b'\0' not in raw:
            assert lib.call('b64encodeUtf8',raw)==(0,base64.b64encode(raw))
            assert lib.call('b64decodeUtf8',base64.b64encode(raw))==(0,raw)
            count+=2
        count+=1
    assert lib.call('b64decodeUtf8',b'bad!')==(10001,None)
    assert lib.call('b64encodeUtf8',b'')==(0,b'')
    assert lib.call('b64decodeUtf8',b'')==(0,b'')
    print(lib.path.name,'Unicode comparisons',count+3,'PASS',flush=True)
    def thread(seed):
        rng=random.Random(seed);n=0
        for i in range(1500):
            size=rng.choice([0,1,15,16,17,255,256,4096,65536,1048576])
            raw=rng.randbytes(size).replace(b'\0',b'\1')
            wire=raw.decode('latin1').encode('utf8');b64=base64.b64encode(raw)
            assert lib.call('b64encode',wire)==(0,b64)
            assert lib.call('b64decode',b64)==(0,wire)
            n+=2
        return n
    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
        print(lib.path.name,'concurrent calls',sum(ex.map(thread,range(6))),'PASS',flush=True)
for path in sys.argv[1:]:
    verify(configure(path))
