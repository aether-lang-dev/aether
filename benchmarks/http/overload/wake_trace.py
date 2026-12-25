"""Diagnostic only. Timestamps inside instrumented handlers are not benchmark scores."""
from collections import Counter
from pathlib import Path
import os, sys, gzip, json, hashlib, itertools, tempfile, platform
import run
import send_trace
import compare
from functools import lru_cache

@lru_cache(maxsize=2)
def coefficients(steps):
    a,b=1,0
    for i in range(steps):
        a,b=31*a%65521,(31*b+i)%65521
    return a,b

def validate(events, record, steps, mode, waves):
    assert steps in (150000, 0) and mode in ('hot','spread')
    kind=1 if steps else 2
    assert len(events)==24+(waves+4)*17
    assert len(record['rows'])==waves+4
    for k,op,status,entry,pre,post,ready in events:
        assert 0<=k<8 and status in (200,429) and 0<entry<=pre<=post<=ready
    for reads in (events[:16],events[-8:]):
        for i,e in enumerate(reads):
            assert e[:3]==[i%8,0,200]
            if i: assert reads[i-1][-1]<=e[3]
    prev=events[15][-1]
    seen=[0]*8
    count=Counter()
    for i,(batch,probe) in enumerate(record['rows']):
        start=16+i*17
        group=events[start:start+16]
        p=events[start+16]
        assert prev<=min(e[3] for e in group) and max(e[6] for e in group)<=p[3]
        prev=p[6]
        assert len(batch)==16
        assert [x[0] for x in batch]==[0 if mode=='hot' else (i+j)%8 for j in range(16)]
        assert p[:3]==[batch[0][0],kind,200] and probe[:2]==[p[0],200]
        assert Counter((e[0],e[1],e[2]) for e in group)==Counter((x[0],kind,x[1]) for x in batch)
        for k,status,*_ in batch+[probe]:
            if status==200: seen[k]+=1
            if i>=4: count[status]+=1
    assert prev<=events[-8][3]
    assert record['totals']==[[200,f'{n}:{n}'] for n in seen]
    s=record['summary']
    assert count[200]==s['accepted'] and count[429]==s['rejected']
    assert not any(s[k] for k in ('failed_probes','unavailable','client_timeouts'))

    compare.check_observations(dict(record,mode=mode), steps, *coefficients(steps), 'trace')

def mutations(events,record,steps,mode,waves):
    for index,field,value in [(0,0,1),(16,3,0),(16,4,0),(16,5,0),(16,6,0),
                              (16,2,429 if events[16][2]==200 else 200),
                              (16,1,0),(32,2,429),(-1,0,0), (32,3,1)]:
        copy=[x[:] for x in events]
        copy[index][field]=value
        try: validate(copy,record,steps,mode,waves)
        except AssertionError: continue
        raise AssertionError((index,field,value))
    bad_record=dict(record, rows=list(record['rows']))
    batch,probe=bad_record['rows'][4]
    bad_record['rows'][4]=[batch,probe[:2]+['0:0']+probe[3:]]
    try: validate(events,bad_record,steps,mode,waves)
    except ValueError: pass
    else: raise AssertionError('inconsistent probe result')
    for bad in (events[:-1],events+[events[0]]):
        try: validate(bad,record,steps,mode,waves)
        except AssertionError: continue
        raise AssertionError('wrong length')

def check_pool(events, starts, picks):
    assert 1 <= len(starts) <= 64 and min(starts)>0
    assert len(picks)==len(events)
    previous={}
    for event,(tid,origin,queued,picked,admitted) in zip(events,picks):
        assert 0<=tid<len(starts) and origin in (1,2,3)
        assert 0<queued<=picked<=event[3] and starts[tid]<=picked
        assert admitted==int(event[2]==200)
        if origin==3:
            assert tid in previous and previous[tid][:2]==(queued,picked)
        if tid in previous:
            assert previous[tid][2] <= (event[3] if origin==3 else picked)
        previous[tid]=queued,picked,event[-1]

def corrupt_pool(events, starts, picks):
    for field,bad in enumerate((len(starts),3,0,events[0][3]+1,0)):
        copy=[x[:] for x in picks]
        copy[0][field]=bad
        try: check_pool(events,starts,copy)
        except AssertionError: continue
        raise AssertionError(field)
    for bad_starts,bad_picks in [([],picks),(starts,picks[:-1]),([0]+starts[1:],picks)]:
        try: check_pool(events,bad_starts,bad_picks)
        except AssertionError: continue
        raise AssertionError('worker metadata')

def check_routes(events,routes):
    assert len(events)==len(routes)
    active=[[] for _ in range(8)]
    for i,(e,r) in enumerate(zip(events,routes)):
        assert len(r)==8 and r[0]==i
        if e[2]==429:
            assert r[1:]==[0]*7
            continue
        _,lock,acquired,sent,seen,take,free,reply=r
        # FIFO publication precedes observation. Its producer can be
        # descheduled before taking the post-enqueue timestamp.
        assert 0<e[5]<=lock<=acquired<=sent<=e[6]
        assert acquired<=seen<=take<=free<=reply<=e[6]
        active[e[0]].append((take,reply,e[5]))
    for pending in active:
        prior=0
        held=[]
        # A single actor handles these requests serially. During a take
        # there can be only one other definitely reserved message.
        for take,reply,admit in sorted(pending,reverse=True):
            assert not prior or reply<=prior
            prior=take
            held=[a for a in held if a<take]
            assert len(held)<2
            held.append(admit)
    # Restrict candidates to their independent burst of 16 clients.
    for i,e in enumerate(events):
        if e[2]!=429: continue
        lo=i-(i-16)%17
        spans=[(max(e[4],a[4]),min(e[5],r[6]))
               for a,r in zip(events[lo:lo+16],routes[lo:lo+16])
               if a[0]==e[0] and a[2]==200]
        assert any(max(x[0],y[0])<=min(x[1],y[1])
                   for x,y in itertools.combinations(spans,2))

def corrupt_routes(events,routes):
    for field in range(8):
        bad=[r[:] for r in routes]
        bad[0][field]=-1
        try: check_routes(events,bad)
        except AssertionError: continue
        raise AssertionError(('route',field))
    for bad in (routes[:-1],routes+[routes[-1]]):
        try: check_routes(events,bad)
        except AssertionError: continue
        raise AssertionError('route count')

def test_routes():
    # Force a full mailbox with both slots reserved. The first sender's
    # post-enqueue timestamp comes after the actor already replied.
    events=[[0,0,200,1,2,3,10] for _ in range(16)]
    routes=[[i,4,5,6,7,8,9,10] for i in range(16)]
    for i in range(16):
        events[i][0]=i%8
        if i>=8:
            events[i][3:]=[x+10 for x in events[i][3:]]
            routes[i][1:]=[x+10 for x in routes[i][1:]]
    events += [[0,2,200,21,22,23,56],[0,2,200,22,23,24,60],
               [0,2,429,27,28,29,30]]
    routes += [[16,24,25,49,31,32,33,35],[17,25,50,51,52,53,54,55],[18]+[0]*7]
    check_routes(events,routes)
    for i,j,value in [(18,1,1),(16,4,24),(16,5,30),(16,6,31),
                      (16,7,54),(17,7,61),(17,0,16)]:
        bad=[r[:] for r in routes]
        bad[i][j]=value
        try: check_routes(events,bad)
        except AssertionError: continue
        raise AssertionError(('invalid route accepted',i,j))
    for e,r in [([0,2,429,34,36,37,38],[18]+[0]*7),
                ([0,2,200,27,28,29,60],[18,30,55,56,57,58,59,60])]:
        try: check_routes(events[:-1]+[e],routes[:-1]+[r])
        except AssertionError: continue
        raise AssertionError('invalid occupancy accepted')

def check_scheduler(events,routes,stats,linux):
    assert len(events)==len(routes)==len(stats)
    by_core={}
    for i,(e,r,row) in enumerate(zip(events,routes,stats)):
        assert len(row)==25 and row[0]==i
        if e[2]==429:
            assert not any(row[1:])
            continue
        seen,done=row[1:13],row[13:]
        assert r[4]<=seen[0]<=seen[-1]<=r[5]
        assert r[7]<=done[0]<=done[-1]<=e[6]
        for sample in (seen,done):
            t,core,cpu,vol,inv,y,c0,c1,p,p0,p1,end=sample
            assert 1<=core<=16 and min(sample)>=0
            if linux: assert cpu>0
            else: assert cpu==vol==inv==0
            if linux and p: assert 0<c0<=c1<=cpu
            else: assert c0==c1==0
            for count,a,b in [(p,p0,p1)]:
                if count: assert 0<a<=b<=t
                else: assert a==b==0
            by_core.setdefault(core,[]).append(sample)
    for group in by_core.values():
        group.sort(key=lambda s:(s[0],s[-1],s[2:]))
        for a,b in zip(group,group[1:]):
            assert a[-1]<=b[0]
            assert all(a[j]<=b[j] for j in (2,3,4,5,8))
            if a[8]==b[8]: assert a[6:11]==b[6:11]
            else: assert b[9]>=a[-1] and b[6]>=a[2]

def check_wakes(events, routes, wakes):
    assert len(events)==len(routes)==len(wakes)
    for e,r,(target,start,end) in zip(events,routes,wakes):
        if e[2]==429:
            assert target==start==end==0
        else:
            assert 1<=target<=16
            if start or end: assert r[3]<=start<=end<=e[6]

def check_io(events,picks,reads,linux):
    assert len(events)==len(picks)==len(reads)
    for i,(event,pick,row) in enumerate(zip(events,picks,reads)):
        assert len(row)==13 and row[0]==i
        w,c=row[1:7],row[7:]
        assert 0<pick[3]<=w[0]<=w[1]<=w[4]<=w[5]==event[3]
        assert all(x>=0 for x in row)
        if w[2] or w[3]: assert w[1]<=w[2]<=w[3]<=w[4]
        if linux:
            assert 0<c[0]<=c[1]<=c[4]<=c[5]
            if w[2]: assert c[1]<=c[2]<=c[3]<=c[4]
            else: assert c[2]==c[3]==0
        else: assert not any(c)

def io_tests():
    events=[[0,1,200,20],[1,1,200,50]]
    picks=[[0,2,2,5],[0,2,24,26]]
    reads=[[0,6,7,10,12,15,20,1,2,3,4,5,6],[1,30,31,0,0,41,50,7,8,0,0,9,10]]
    check_io(events,picks,reads,True)
    for i,j,v in [(0,0,1),(0,1,4),(0,2,5),(0,3,0),(0,4,16),(0,5,21),(0,6,19),
                  (0,7,0),(0,8,0),(0,9,1),(0,10,6),(0,11,9),(0,12,4),(1,9,8),(1,3,32)]:
        bad=[r[:] for r in reads]
        bad[i][j]=v
        try: check_io(events,picks,bad,True)
        except AssertionError: continue
        raise AssertionError(('undetected read fault',i,j,v))

def scheduler_tests():
    e=[[0,2,200,1,2,3,90],[0,2,429,20,21,22,23]]
    r=[[0,4,5,6,30,36,37,70],[1]+[0]*7]
    row=[0,31,1,14,2,3,1,7,10,1,12,16,32,71,1,28,3,4,2,7,10,1,12,16,72]
    stats=[row,[1]+[0]*24]
    check_scheduler(e,r,stats,True)
    wakes=[[1,7,15],[0,0,0]]
    check_wakes(e,r,wakes)
    for i,j,v in [(0,0,0),(0,1,5),(0,1,16),(0,2,91),(1,1,7)]:
        bad=[x[:] for x in wakes]
        bad[i][j]=v
        try: check_wakes(e,r,bad)
        except AssertionError: continue
        raise AssertionError(('undetected wake fault',i,j,v))
    for i,j,v in [(0,0,1),(0,1,29),(0,2,0),(0,3,0),(0,4,-1),(0,5,-1),
                  (0,6,-1),(0,18,0),(0,7,11),(0,11,34),(0,12,37),(0,13,69),(0,15,13),
                  (0,16,1),(0,17,2),(0,19,30),(0,21,0),(0,22,13),(0,24,91),(1,1,42)]:
        bad=[x[:] for x in stats]
        bad[i][j]=v
        try: check_scheduler(e,r,bad,True)
        except AssertionError: continue
        raise AssertionError(('undetected sample fault',i,j,v))

def main():
    assert __debug__ and run.CLIENTS==16
    smoke=sys.argv[1]=='smoke'
    assert smoke or (sys.argv[1]=='trace' and sys.platform=='linux')
    if smoke:
        test_routes()
        scheduler_tests()
        io_tests()
    waves=2 if smoke else 300
    folder=Path(sys.argv[2]).resolve()
    binaries={k:folder/(k+('.exe' if os.name=='nt' else '')) for k in ('stock',)}
    proc=run.psutil.Process()
    cpus=sorted(proc.cpu_affinity())
    assert len(cpus)>=4
    cores,client=cpus[:2],cpus[2:4]
    proc.cpu_affinity(client)
    def background():
        pct=run.psutil.cpu_percent(interval=1,percpu=True)
        return [pct[i] for i in cpus[:4]]
    meta=dict(diagnostic=True,platform=platform.platform(),waves=waves,cores=cores,client=client,
              sha256={k:hashlib.sha256(p.read_bytes()).hexdigest() for k,p in binaries.items()})
    assert len(set(meta['sha256'].values()))==1
    if not smoke: meta['before']=background()
    orders=[tuple(binaries)]*6
    records=[]
    for steps in (150000,0):
        for i,order in enumerate(orders[:1] if smoke else orders):
            for mode in ('hot','spread'):
                for name in order:
                    with tempfile.TemporaryDirectory(dir=folder) as tmp:
                        old=Path.cwd()
                        try:
                            os.chdir(tmp)
                            result,sends=send_trace.capture(binaries[name],cores,mode,waves,None,steps)
                            events=[list(map(int,s.split())) for s in Path('events.txt').read_text().splitlines()]
                            pool={}
                            if name!='go':
                                starts=list(map(int,Path('workers.txt').read_text().splitlines()))
                                picks=[list(map(int,line.split())) for line in Path('picks.txt').read_text().splitlines()]
                                wakes=[pick[5:] for pick in picks]
                                picks=[pick[:5] for pick in picks]
                                check_pool(events,starts,picks)
                                if smoke: corrupt_pool(events,starts,picks)
                                routes=[list(map(int,line.split())) for line in Path('routes.txt').read_text().splitlines()]
                                check_routes(events,routes)
                                if smoke: corrupt_routes(events,routes)
                                stats=[list(map(int,line.split())) for line in Path('scheduler.txt').read_text().splitlines()]
                                check_scheduler(events,routes,stats,sys.platform=='linux')
                                check_wakes(events,routes,wakes)
                                reads=[list(map(int,line.split())) for line in Path('io.txt').read_text().splitlines()]
                                check_io(events,picks,reads,sys.platform=='linux')
                                pool=dict(sends=sends,reads=reads,wakes=wakes,starts=starts,picks=picks,routes=routes,stats=stats)
                        finally: os.chdir(old)
                    validate(events,result,steps,mode,waves)
                    send_trace.pair(result,events,routes,reads,sends,steps,sys.platform=='linux')
                    if smoke:
                        send_trace.faults(result,events,routes,reads,sends,steps)
                        mutations(events,result,steps,mode,waves)
                    else:
                        records.append(dict(steps=steps,mode=mode,server=name,round=i+1,events=events,record=result,**pool))
                print('validated',steps,i+1,mode,order,flush=True)
    if not smoke:
        meta['after']=background()
        assert len(records)==24
        with gzip.open(folder/'admission.json.gz','wt') as f:
            json.dump(dict(meta=meta,records=records),f,separators=(',',':'))
    else: print('PASS 4 server cases with send, read, sample, wake, worker, route and response fault checks')
if __name__=='__main__':
    main()
