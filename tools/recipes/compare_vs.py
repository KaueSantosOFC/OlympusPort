import struct, collections, sys
S=sys.argv[1]
fnv2aes=collections.defaultdict(set)
for l in open('out/shader_scan/hashmap.tsv'):
    f,a,t,fe,w,o=l.split('\t'); fnv2aes[f].add(a)
d=open('third_party/_ext/GOW3rehooked/assets/shader_cache/recipes-hash2-aes.bin','rb').read()
at=8; rec=collections.defaultdict(list)
while at+8<=len(d):
    t,sz=struct.unpack_from('<II',d,at); body=d[at+8:at+8+sz]; at+=8+sz
    if t in (1,3) and sz>=200:
        code,fetch=struct.unpack_from('<QQ',body,0); nspec,stage,rect=struct.unpack_from('<HBB',body,192)
        spec=struct.unpack_from(f'<{nspec}Q',body,200)
        rec[f'{code:016x}'].append(dict(stage=stage,spec=spec,fetchhash=fetch,rsrc1=struct.unpack_from('<I',body,16)[0],rsrc2=struct.unpack_from('<I',body,20)[0]))
def theirs(x):
    c=collections.Counter()
    for w in x['spec']:
        if w>>11&1:
            dst=w>>32&0xffff; c[(w>>16&0xff,w>>24&0xff,''.join(str(dst>>(3*i)&7) for i in range(4)))]+=1
    return c
rows=[]
for line in open(S+'ingredientes.tsv'):
    if line.startswith('#'): continue
    f=line.rstrip('\n').split('\t')
    if len(f)<10: continue
    r=dict(vs=f[1],ps=f[2])
    for x in f[8:]:
        k,_,v=x.partition(' '); r[k]=v
    rows.append(r)
ok=nok=norec=nofetch=bad=0; ex=[]
for r in rows:
    if not r.get('FETCH'): nofetch+=1; continue
    ours=collections.Counter(); good=True
    for a in r['FETCH'].split():
        try:
            sem,rest=a.split(':'); dfmt,nfmt,dst,step,st=rest.split('/'); ours[(int(dfmt),int(nfmt),dst)]+=1
        except ValueError: good=False
    if not good: bad+=1; continue
    recs=[x for a in fnv2aes.get(r['vs'],()) for x in rec.get(a,())]
    if not recs: norec+=1; continue
    if any(theirs(x)==ours for x in recs): ok+=1
    else:
        nok+=1
        if len(ex)<4: ex.append((dict(ours), [dict(theirs(x)) for x in recs[:3]]))
print(f'VS com fetch: casam formatos {ok}, nao casam {nok}, sem receita {norec}; sem fetch {nofetch}; linhas cortadas {bad}')
for e in ex: print(' ', e)
