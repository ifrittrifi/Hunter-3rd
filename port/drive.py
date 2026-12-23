"""drive.py "tok tok ..." : tok = key[:hold[:wait]] (keys u d l r o x t s start L R), wN = wait,
a<x>,<y>:N = analog. Takes a screenshot after the sequence, saved to work/now.png."""
import sys,time,os
from PIL import Image
K=dict(select=1,start=8,u=0x10,r=0x20,d=0x40,l=0x80,L=0x100,R=0x200,t=0x1000,o=0x2000,x=0x4000,s=0x8000)
R=os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
log=R+'/run/run.log'
n=open(log,errors='replace').read().count('ack shot')
cmds=[]; shots=[]
for tok in sys.argv[1].split():
    p=tok.split(':')
    if tok[0]=='w': cmds.append(f'0 128 128 {tok[1:]}')
    elif tok[0]=='a':
        x,y=p[0][1:].split(','); cmds.append(f'0 {x} {y} {p[1]}')
    elif tok=='S':
        shots.append(f'{R}/run/s{len(shots)}.ppm'); cmds.append('s '+shots[-1])
    else:
        m=0
        for k in p[0].split('+'): m|=K[k]
        cmds += [f'{m:x} 128 128 {p[1] if len(p)>1 else 6}', f'0 128 128 {p[2] if len(p)>2 else 60}']
shots.append(R+'/run/now.ppm'); cmds.append('s '+shots[-1])
with open(R+'/run/fifo','w') as f: f.write('\n'.join(cmds)+'\n')
t=time.time()
while open(log,errors='replace').read().count('ack shot')<n+len(shots):
    if time.time()-t>200 or os.system('pgrep -x mhphost >/dev/null'): print('game stopped or stalled'); break
    time.sleep(0.3)
ims=[Image.open(f).convert('RGB') for f in shots if os.path.exists(f)]
if len(ims)==1: ims[0].save(R+'/work/now.png')
elif ims:
    s=Image.new('RGB',(480*3,284*((len(ims)+2)//3)),(255,0,255))
    for i,im in enumerate(ims): s.paste(im.resize((480,272)),(i%3*480,i//3*284))
    s.save(R+'/work/now.png')
