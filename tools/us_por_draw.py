import re,sys,collections
# uso: tools/us_por_draw.py gow3.log [padrao_cmd]  -> us/draw por fase (frames >= 600 draws), separado pelo ultimo [CMD] que casa padrao_cmd
log=sys.argv[1]; pat=sys.argv[2] if len(sys.argv)>2 else None
side='todos'; acc=collections.defaultdict(lambda: collections.defaultdict(float))
PH='alvos programa estado buffers texturas vertices chamada'.split()
for line in open(log,errors='replace'):
    if pat:
        m=re.search(r'\[CMD\] ('+pat+r'.*)',line)
        if m: side=m.group(1).strip(); continue
    if not line.startswith('[GPU TEMPO] por frame'): continue
    d=re.search(r'trabalho: (\d+) draws',line)
    if not d or int(d.group(1))<600: continue
    n=int(d.group(1)); a=acc[side]; a['n']+=1; a['draws']+=n
    for k,v in re.findall(r'(alvos|programa|estado|buffers|texturas|vertices|chamada) ([\d.]+) ms',line): a[k]+=float(v)
    for k,v in re.findall(r'(ShaderCode|ProgramSpec|BindStageBuffers|RefreshFlatBuf|Upload|BindTextures|BindVertexInputs|CachedRangeFor|ResolveStream) ([\d.]+)',line.split('subfases:')[-1].split(';')[0]): a['s.'+k]+=float(v)
for s,a in acc.items():
    tot=sum(a[k] for k in PH)
    print('%-22s janelas %2d draws/frame %4.0f  us/draw %.2f |'%(s[:22],a['n'],a['draws']/a['n'],1000*tot/a['draws']),' '.join('%s %.2f'%(k,1000*a[k]/a['draws']) for k in PH))
    print('%-22s'%'', ' '.join('%s %.2f'%(k[2:],1000*a[k]/a['draws']) for k in a if k.startswith('s.')))
