# Analiza el ultimo psp2core de la Vita (F:) contra build/abgo.elf
import sys,struct,gzip,glob,os,subprocess,re
P=os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ALL = "--all" in sys.argv
if ALL: sys.argv.remove("--all")
DEEP = "--deep" in sys.argv
if DEEP: sys.argv.remove("--deep")
dumps=sorted(glob.glob('F:/data/psp2core-*.psp2dmp'),key=os.path.getmtime)
f=sys.argv[1] if len(sys.argv)>1 else dumps[-1]
print('dump:',os.path.basename(f))
b=gzip.open(f).read(); u32=lambda o: struct.unpack_from('<I',b,o)[0]
phoff=u32(28); phn=struct.unpack_from('<H',b,44)[0]; notes={}; loads=[]
for i in range(phn):
    t,off,va,pa,fs,ms=struct.unpack_from('<6I',b,phoff+i*32)
    if t==4:
        o=off
        while o<off+fs:
            nsz,dsz,nt=struct.unpack_from('<3I',b,o)
            name=b[o+12:o+12+nsz].split(b'\0')[0].decode(errors='replace')
            d=o+12+((nsz+3)&~3); notes[name]=b[d:d+dsz]; o=d+((dsz+3)&~3)
    elif t==1 and fs: loads.append((va,off,fs))
def rd(v):
    for va,off,fs in loads:
        if va<=v<va+fs-3: return u32(off+v-va)
ti=notes['THREAD_INFO']; n=struct.unpack_from('<I',ti,4)[0]; o=8; threads={}
for k in range(n):
    sz,tid=struct.unpack_from('<II',ti,o); name=ti[o+8:o+40].split(b'\0')[0].decode()
    w=struct.unpack_from('<%dI'%((sz-40)//4),ti,o+40); threads[tid]=(name,w); o+=sz
tr=notes['THREAD_REG_INFO']; n=struct.unpack_from('<I',tr,4)[0]; o=8; regs={}
for k in range(n):
    sz,tid=struct.unpack_from('<II',tr,o); regs[tid]=struct.unpack_from('<17I',tr,o+8); o+=sz
# offset del eboot: hilo principal ABGO00002 entry vs ELF entry
elf=os.path.join(P,'build','abgo.elf')
eb=open(elf,'rb').read(); e_entry=struct.unpack_from('<I',eb,24)[0]
main=[t for t,(nm,w) in threads.items() if nm.startswith('ABGO')][0]
off=threads[main][1][3]-e_entry
mods={'gnustl':(0x98000000,0xD1000),'Skynest':(0x99000000,0x55E000),'ABK':(0x9A000000,0xD64000)}
A2L=r'C:/vitasdk-softfp/bin/arm-vita-eabi-addr2line.exe'
def where(a):
    for m,(base,sz) in mods.items():
        if base<=a<base+sz: return '%s+0x%X'%(m,a-base)
    if 0x81000000<=a-off<0x81400000:
        r=subprocess.run([A2L,'-f','-C','-e',elf,'0x%X'%(a-off)],capture_output=True,text=True).stdout.split('\n')
        return 'loader:%s (%s)'%(r[0],os.path.basename(r[1]) if len(r)>1 else '')
    return '0x%08X'%a
for tid,(nm,w) in threads.items():
    if tid not in regs: continue
    r=regs[tid]; pc=r[15]
    if pc>=0xE0000000 and nm not in ("ABGO00002",) and not ALL: continue
    print('\n== hilo %08X %s  estado=%08X'%(tid,nm,w[2]))
    print('   pc =',where(pc)); print('   lr =',where(r[14]))
    print('   r0-r3: %08X %08X %08X %08X'%r[0:4])
    seen=0; sp=r[13]
    for v in range(sp,sp+(0x3000 if DEEP else 0x800),4):
        x=rd(v)
        if x is None: break
        if (0x98000000<=x<0x9AD64000) or (0x81000000<=x-off<0x81300000 and x&1):
            print('   pila %08X: %s'%(v,where(x))); seen+=1
            if seen>=(40 if DEEP else (6 if ALL else 12)): break
