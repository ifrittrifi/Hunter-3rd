"""Recompile captured overlays (work/ovl/<name>@<addr>) into work/generated."""
import glob, os, re, struct, subprocess, shutil
W=os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),'work')
T=W+'/build/tools/allegrexrecomp/allegrexrecomp'
def fnv(d):
    h=2166136261
    for b in d: h=((h^b)*16777619)&0xffffffff
    return h
table=[]
for f in sorted(glob.glob(W+'/ovl/*@*')):
    name,addr=os.path.basename(f).split('@'); addr=int(addr,16)
    d=open(f,'rb').read(); text=struct.unpack_from('<I',d,12)[0]
    pre='ovl_'+re.sub(r'\W','_',name.replace('.ovl',''))+'_%08x'%addr
    out=W+'/generated/'+pre+'_funcs.c'
    if not os.path.exists(out):
        img=W+'/gen_ovl/'+pre+'.img'; open(img,'wb').write(d[0x40:])
        g=W+'/gen_ovl/'+pre; os.makedirs(g,exist_ok=True)
        subprocess.run([T,'emit-ovl',img,'%X'%(addr+0x40),'%X'%min(text,len(d)-0x40),g,pre],check=True,stdout=subprocess.DEVNULL)
        for e in ('_funcs.c','_funcs.h'): shutil.copy(g+'/'+pre+e,W+'/generated/')
    table.append((name,addr,len(d),fnv(d[:256]),pre))
with open(W+'/generated/ovl_table.c','w') as o:
    o.write('#include <psprecomp/overlay.h>\n')
    for t in table: o.write('void %s_register(void);\n'%t[4])
    o.write('const psp_ovl_desc psp_ovl_table[] = {\n')
    for n,a,s,h,p in table: o.write('  {"%s",0x%08Xu,0x%Xu,0x%08Xu,%s_register},\n'%(n,a,s,h,p))
    o.write('  {0,0,0,0,0}\n};\n')
print(len(table),'overlays:',', '.join(t[0] for t in table))
