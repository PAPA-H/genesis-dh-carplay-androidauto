#!/usr/bin/env python3
# Verify dhcp's rate-aware audio sink: send two audio frames of different decodeType,
# check the sink command is respawned with the right %r/%c.
import os, sys, struct, subprocess, tempfile, time
MAGIC=0x55AA55AA
T_PLUGGED=0x02; T_PHASE=0x03; T_AUDIO=0x07; T_HEARTBEAT=0xaa; T_SENDFILE=0x99
T_OPEN=0x01; T_COMMAND=0x08; T_BOXSETTINGS=0x19
def hdr(t,l): return struct.pack('<IIII',MAGIC,l,t,(~t)&0xffffffff)
def readn(fd,n):
    b=b''
    while len(b)<n:
        c=os.read(fd,n-len(b))
        if not c: raise EOFError
        b+=c
    return b
def read_msg(fd):
    h=readn(fd,16); m,l,t,tc=struct.unpack('<IIII',h); return t, (readn(fd,l) if l else b'')
dhcp=sys.argv[1]
ratelog=tempfile.mktemp(prefix='ratelog-')
c_r,c_w=os.pipe(); s_r,s_w=os.pipe()
for fd in (c_r,c_w,s_r,s_w): os.set_inheritable(fd,True)
# audio template that records the rate/channels it was launched with
A=f"printf 'R=%r C=%c\\n' >> {ratelog}; cat > /dev/null"
p=subprocess.Popen([dhcp,'-t',f'{c_r},{s_w}','-A',A],pass_fds=(c_r,c_w,s_r,s_w))
os.close(c_r); os.close(s_w)
# drain init until wifiConnect(1002)
end=time.time()+6
while time.time()<end:
    t,pl=read_msg(s_r)
    if t==T_COMMAND and struct.unpack('<I',pl)[0]==1002: break
# feed: plugged, phase, then two audio PCM frames of different decodeType
os.write(c_w,hdr(T_PLUGGED,4)+struct.pack('<I',3))
os.write(c_w,hdr(T_PHASE,4)+struct.pack('<I',8))
# decodeType 4 = 48000/2
pcm=struct.pack('<4h',1,2,3,4)
os.write(c_w,hdr(T_AUDIO,12+len(pcm))+struct.pack('<IfI',4,1.0,0)+pcm)
time.sleep(0.2)
# decodeType 5 = 16000/1  -> should respawn sink
os.write(c_w,hdr(T_AUDIO,12+len(pcm))+struct.pack('<IfI',5,1.0,0)+pcm)
time.sleep(0.2)
# decodeType 4 again -> respawn back to 48000/2
os.write(c_w,hdr(T_AUDIO,12+len(pcm))+struct.pack('<IfI',4,1.0,0)+pcm)
time.sleep(0.3)
os.close(c_w)
try: p.wait(timeout=5)
except: p.kill()
got=open(ratelog).read().strip() if os.path.exists(ratelog) else ''
print("ratelog:"); print(got)
try: os.unlink(ratelog)
except: pass
want=['R=48000 C=2','R=16000 C=1','R=48000 C=2']
lines=[l.strip() for l in got.splitlines() if l.strip()]
if lines==want: print("\nRATE TEST PASS"); sys.exit(0)
print("\nRATE TEST FAIL want",want,"got",lines); sys.exit(1)
