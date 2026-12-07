import re,sys,collections
d=collections.defaultdict(lambda:[0,0]); bl=collections.defaultdict(list)
files=sys.argv[1:]
for fi,fn in enumerate(files):
  for l in open(fn):
    f=dict(re.findall(r'(\w+)=(\S+)',l)); ch=l.split()[2]
    k=(f['No'],ch,f['pk'],f['rate'],f['cl'],f['per'])
    nb=f['nb'] if fi==0 else f['nb']+str(fi)
    d[k+(nb,)][0]+=int(f['ok']); d[k+(nb,)][1]+=40
    m=re.search(r'blanked ([\d.]+)%',l)
    if m: bl[(k,nb)].append(float(m.group(1)))
cols=sorted({k[-1] for k in d},key=lambda c:(c!='off',c))
keys=sorted({k[:-1] for k in d},key=lambda k:(k[1],-int(k[0]),int(k[2]) if k[2]!='none' else 0,k[3]))
print("chan No   peak  noise          "+"  ".join(f"{c:>8s}" for c in cols)+"   blanked%")
for k in keys:
    ty={'20':'clicks 20/s','5':'crashes 5/s','120':'buzz 120/s','0':'none'}.get(k[3],k[3])
    row="  ".join(f"{d[k+(c,)][0]:3d}/{d[k+(c,)][1]:<4d}" for c in cols)
    b=" ".join(f"{sum(v)/len(v):.1f}" for c in cols if (v:=bl.get((k,c))))
    print(f"{k[1]:4s} {k[0]:4s} {k[2]:>4s}dB {ty:13s} {row}   {b}")
