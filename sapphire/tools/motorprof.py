import os
# motorprof.py KPROF BASEHEX PID: the program's user samples in the engine by function; the rest by page
import sys,bisect,collections,subprocess
nm=subprocess.run(['llvm-nm','-nC',os.environ.get('ENGINE','ArcturusEngine')],capture_output=True,text=True).stdout
N=[]
for l in nm.splitlines():
    p=l.split(' ',2)
    if len(p)==3 and p[0]: N.append((int(p[0],16),p[2]))
A=[a for a,_ in N]; b=int(sys.argv[2],16); c=collections.Counter(); o=collections.Counter(); par=collections.Counter(); t=0; u=0
def f(x):
    i=bisect.bisect_right(A,x-b)-1; return N[i][1][:110] if 0<=i and x-b<A[-1]+0x10000 else None
for l in open(sys.argv[1]):
    w=l.split()
    if len(w)<3 or w[0]!=sys.argv[3]: continue
    t+=1; x=int(w[2],16)
    if x>1<<40: o['kernel']+=1; continue
    u+=1; n=f(x)
    if n: c[n]+=1; par[n+'  <  '+(f(int(w[3],16)-4) or 'other' if len(w)>3 else '?')]+=1
    else: o[hex(x>>16)]+=1
print(t,'looks',u,'user; engine',sum(c.values()),'; else',o.most_common(8))
for k,v in c.most_common(38): print('%5d %4.1f%% %s'%(v,100*v/u,k))
