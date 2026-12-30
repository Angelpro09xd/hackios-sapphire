# cpudif.py: "== name" blocks of two ps lists split by "--": processor time by process
import re,sys
def f(t):
    d={}
    for m in re.finditer(r'^ *(\d+) +(\d+):([\d.]+) +(.*)$',t,re.M): d[m[1]]=(int(m[2])*60+float(m[3]),m[4].split('/')[-1][:26])
    return d
for bl in sys.stdin.read().split('== ')[1:]:
    n,_,r=bl.partition('\n'); seg=re.search(r'SECS ([\d.]+)',r); a,_,b=r.partition('--\n'); A,B=f(a),f(b); s=float(seg[1]) if seg else 1
    x=sorted(((v[0]-A.get(k,(0,))[0],v[1]) for k,v in B.items()),reverse=True)
    print('%-10s %4.1f s, total %3.0f%% |'%(n,s,100*sum(i[0] for i in x)/s),', '.join('%s %.0f%%'%(i[1],100*i[0]/s) for i in x[:7] if i[0]>.05))
