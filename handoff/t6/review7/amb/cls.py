import sys,collections,re
def cl(g,c):
    # g: gcc verdict (E or number), c: cpplet
    if g=='E':
        if c=='E': return 'ok-rej'
        if c.startswith('X'): return 'loud-nonamb'   # rejected/trapped loudly, not as ambiguous
        return 'SILENT-ACCEPT-AMBIG'
    else:
        if c==g: return 'ok'
        if c=='E': return 'FALSE-REFUSAL'
        if c.startswith('X'): return 'loud-wrong'
        return 'WRONG-PICK'
cnt=collections.Counter(); ex=collections.defaultdict(list)
for line in open(sys.argv[1]):
    p=line.split(); f=p[0]; d=dict(x.split('=',1) for x in p[1:])
    if (d['g']=='E')!=(d['c']=='E'): cnt['gcc!=clang']+=1; ex['gcc!=clang'].append(f)
    for tag,gk,ck in (('h64','g','h64'),('ha','ga','ha'),('b64','g','b64'),('ba','ga','ba')):
        k=tag+':'+cl(d[gk],d[ck]); cnt[k]+=1; ex[k].append(f)
for k in sorted(cnt): print(k,cnt[k],' '.join(ex[k][:6]))
