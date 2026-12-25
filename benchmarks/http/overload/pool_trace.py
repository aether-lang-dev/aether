"""Diagnostic only. Timestamps inside instrumented handlers are not benchmark scores."""
from collections import Counter
from pathlib import Path
import os, sys, gzip, json, hashlib, itertools, tempfile, platform
import run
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

def main():
    assert __debug__ and run.CLIENTS==16
    smoke=sys.argv[1]=='smoke'
    assert smoke or (sys.argv[1]=='trace' and sys.platform=='linux')
    waves=2 if smoke else 300
    folder=Path(sys.argv[2]).resolve()
    binaries={k:folder/(k+('.exe' if os.name=='nt' else '')) for k in ('stock','go','trial')}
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
    assert len(set(meta['sha256'].values()))==3
    if not smoke: meta['before']=background()
    orders=list(itertools.permutations(binaries))
    records=[]
    for steps in (150000,0):
        for i,order in enumerate(orders[:1] if smoke else orders):
            for mode in ('hot','spread'):
                for name in order:
                    with tempfile.TemporaryDirectory(dir=folder) as tmp:
                        old=Path.cwd()
                        try:
                            os.chdir(tmp)
                            result=run.run(binaries[name],cores,mode,waves,None,steps)
                            events=[list(map(int,s.split())) for s in Path('events.txt').read_text().splitlines()]
                            pool={}
                            if name!='go':
                                starts=list(map(int,Path('workers.txt').read_text().splitlines()))
                                picks=[list(map(int,line.split())) for line in Path('picks.txt').read_text().splitlines()]
                                check_pool(events,starts,picks)
                                if smoke: corrupt_pool(events,starts,picks)
                                pool=dict(starts=starts,picks=picks)
                        finally: os.chdir(old)
                    validate(events,result,steps,mode,waves)
                    if smoke:
                        mutations(events,result,steps,mode,waves)
                    else:
                        records.append(dict(steps=steps,mode=mode,server=name,round=i+1,events=events,record=result,**pool))
                print('validated',steps,i+1,mode,order,flush=True)
    if not smoke:
        meta['after']=background()
        assert len(records)==72
        with gzip.open(folder/'admission.json.gz','wt') as f:
            json.dump(dict(meta=meta,records=records),f,separators=(',',':'))
    else: print('PASS 12 server cases, 13 corruptions per case and 8 worker faults per Aether case')
if __name__=='__main__':
    main()
